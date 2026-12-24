#include "SwitchStorage.h"

#include <switch.h>
#if defined(__SWITCH2__)
#include "SwitchUsbHsFsStub.h"  // no USB drives on the Switch 2 (usb:hs is never opened)
#else
#include <usbhsfs.h>
#endif
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>

#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>

namespace SwitchStorage
{
namespace
{
constexpr size_t kSmbReadAheadMin = 64 * 1024;
constexpr size_t kSmbReadAheadMax = 512 * 1024;
constexpr size_t kSmbReadAheadBudget = 8 * 1024 * 1024;

struct SmbMount;
struct SmbDevice;

struct SmbFile
{
	std::shared_ptr<SmbMount>* lifetime;
	SmbMount* mount;
	smb2fh* handle;
	uint8_t* readAhead;
	size_t readAheadCapacity;
	size_t readAheadOffset;
	size_t readAheadSize;
	unsigned sequentialReads;
	uint64_t position;
	int flags;
	bool openedOnce;
	char path[PATH_MAX];
};

struct SmbDir
{
	std::shared_ptr<SmbMount>* lifetime;
	SmbMount* mount;
	smb2dir* handle;
	struct CachedEntry
	{
		char name[NAME_MAX]{};
		struct stat info{};
	};
	std::vector<CachedEntry>* entries;
	size_t index;
};

// libsmb2 keeps its contexts in one unguarded list, and they are made and destroyed on different threads.
std::mutex s_smbContextMutex;

struct SmbMount
{
	SmbShare config;
	SmbDevice* device = nullptr;
	smb2_context* context = nullptr;
	bool connected = false;
	uint64_t serial = 0;  // of the connection, 0 before the first
	std::atomic_bool retired{false};
	std::atomic_bool lost{false};  // the connection dropped: nothing more is sent on it
	std::atomic_bool refused{false};  // the first connection, by the server: not tried again
	std::mutex ioMutex;
	size_t readAheadBytes = 0;

	~SmbMount()
	{
		closeConnection();
	}

	void closeConnection()
	{
		if (!context)
			return;
		if (connected && !lost.load(std::memory_order_acquire))
			smb2_disconnect_share(context);
		std::lock_guard<std::mutex> lock(s_smbContextMutex);
		smb2_destroy_context(context);
		context = nullptr;
		connected = false;
	}
};

// Keep mounted devoptabs alive while descriptors may reference them.
struct SmbDevice
{
	std::string deviceName;
	std::string rootPath;
	devoptab_t devoptab{};
	std::shared_ptr<SmbMount> mount;
};

bool EnsureReadAheadBuffer(SmbFile* file, size_t desired)
{
	desired = std::clamp(desired, kSmbReadAheadMin, kSmbReadAheadMax);
	if (file->readAhead && file->readAheadCapacity >= desired)
		return true;
	const size_t additional = desired - file->readAheadCapacity;
	if (file->mount->readAheadBytes > kSmbReadAheadBudget - additional)
		return false;
	void* resized = std::realloc(file->readAhead, desired);
	if (!resized)
		return false;
	file->readAhead = static_cast<uint8_t*>(resized);
	file->readAheadCapacity = desired;
	file->mount->readAheadBytes += additional;
	return true;
}

void ReleaseReadAheadBuffer(SmbFile* file)
{
	if (!file->readAhead)
		return;
	std::free(file->readAhead);
	file->readAhead = nullptr;
	file->mount->readAheadBytes -= file->readAheadCapacity;
	file->readAheadCapacity = 0;
	file->readAheadOffset = 0;
	file->readAheadSize = 0;
	file->sequentialReads = 0;
}

int SynchronizeFilePosition(SmbFile* file)
{
	if (file->readAheadSize == 0)
		return 0;
	uint64_t resultPosition = 0;
	const int64_t result = smb2_lseek(file->mount->context, file->handle,
		static_cast<int64_t>(file->position), SEEK_SET, &resultPosition);
	if (result < 0)
		return static_cast<int>(result);
	file->readAheadOffset = 0;
	file->readAheadSize = 0;
	return 0;
}

std::mutex s_mountMutex;
std::vector<std::shared_ptr<SmbMount>> s_smbMounts;
std::atomic<uint64_t> s_smbConnections{0};
std::vector<std::unique_ptr<SmbDevice>> s_smbDevices;
// Unmounted, their connection still to close: that can wait on the network, so the keeper does it.
std::vector<std::shared_ptr<SmbMount>> s_smbClosing;
std::mutex s_keeperMutex;
std::condition_variable s_keeperWake;
std::thread s_keeper;
std::atomic_bool s_keeperStop{false};
bool s_keeperKick = false;
std::atomic_bool s_usbInitialized{false};
std::mutex s_usbInitMutex;
std::mutex s_usbMutex;
std::vector<UsbHsFsDevice> s_usbDevices;
std::mutex s_usbCallbackMutex;
UsbStatusCallback s_usbCallback = nullptr;
void* s_usbCallbackData = nullptr;

void usbStatusChanged(const UsbHsFsDevice* devices, u32 count, void*)
{
	{
		std::lock_guard<std::mutex> lock(s_usbMutex);
		s_usbDevices.clear();
		if (devices && count)
			s_usbDevices.assign(devices, devices + count);
	}
	std::lock_guard<std::mutex> callbackLock(s_usbCallbackMutex);
	if (s_usbCallback)
		s_usbCallback(s_usbCallbackData);
}

void hashBytes(uint64_t& hash, const void* data, size_t size)
{
	const auto* bytes = static_cast<const uint8_t*>(data);
	for (size_t index = 0; index < size; ++index)
	{
		hash ^= bytes[index];
		hash *= 1099511628211ULL;
	}
}

template <typename T>
void hashInteger(uint64_t& hash, T value)
{
	for (size_t index = 0; index < sizeof(T); ++index)
	{
		const uint8_t byte = value & 0xff;
		hashBytes(hash, &byte, 1);
		value >>= 8;
	}
}

template <size_t Size>
void hashText(uint64_t& hash, const char (&text)[Size])
{
	hashBytes(hash, text, strnlen(text, Size));
	const uint8_t separator = 0;
	hashBytes(hash, &separator, 1);
}

std::string formatUsbId(const char* prefix, uint64_t hash)
{
	char text[32];
	std::snprintf(text, sizeof(text), "%s-%016llx", prefix, static_cast<unsigned long long>(hash));
	return text;
}

// Of the volume, always the same.
std::string usbVolumeId(const UsbHsFsDevice& device)
{
	constexpr uint64_t start = 14695981039346656037ULL;
	uint64_t physical = start;
	hashInteger(physical, device.vid);
	hashInteger(physical, device.pid);
	hashText(physical, device.serial_number);
	if (!device.serial_number[0])
	{
		hashText(physical, device.manufacturer);
		hashText(physical, device.product_name);
		hashInteger(physical, device.capacity);
	}
	const std::string physicalId = formatUsbId("usbdev", physical);
	uint64_t hash = start;
	hashBytes(hash, physicalId.data(), physicalId.size());
	hashInteger(hash, device.lun);
	hashInteger(hash, device.fs_idx);
	hashInteger(hash, device.fs_type);
	hashInteger(hash, device.capacity);
	return formatUsbId("usbvol", hash);
}

Location makeUsbLocation(const UsbHsFsDevice& device)
{
	Location location;
	location.id = usbVolumeId(device);
	location.path = std::string(device.name) + "/";
	char label[256];
	std::snprintf(label, sizeof(label), "%s - %s%s%s (%llu GiB)", device.name, LIBUSBHSFS_FS_TYPE_STR(device.fs_type),
	              device.product_name[0] ? " - " : "", device.product_name, static_cast<unsigned long long>(device.capacity >> 30));
	location.label = label;
	return location;
}

int fail(_reent* reent, int error)
{
	reent->_errno = error > 0 ? error : EIO;
	return -1;
}

// With the I/O mutex held: whether a request can be sent. Clears the last server status for smbError.
bool smbBegin(SmbMount& mount)
{
	if (mount.lost.load(std::memory_order_acquire))
		return false;
	smb2_set_error(mount.context, "");
	return true;
}

void markSmbLost(SmbMount& mount)
{
	mount.lost.store(true, std::memory_order_release);
}

// With the I/O mutex held: the errno of a request that failed (result < 0, or 0 for no handle).
// One that failed because the connection dropped marks the mount lost and gives ENOTCONN.
int smbError(SmbMount& mount, int result, int fallback = EIO)
{
	const uint32_t status = static_cast<uint32_t>(smb2_get_nterror(mount.context));
	int error = result < 0 ? -result : fallback;
	if (status != 0)
	{
		const int mapped = nterror_to_errno(status);
		if (mapped > 0)
			error = mapped;
	}
	bool lost = error == ETIMEDOUT || error == ENETRESET || error == EPIPE || error == ECONNRESET ||
	            error == ECONNABORTED || error == ENOTCONN || status == SMB2_STATUS_USER_SESSION_DELETED;
	// libsmb2 gives -1, or no handle, when the socket fails: an echo tells that from a failed request
	if (!lost && status == 0 && (result == -1 || result == 0))
		lost = smb2_echo(mount.context) < 0;
	if (lost)
	{
		markSmbLost(mount);
		return ENOTCONN;
	}
	return error;
}

bool validId(const std::string& id)
{
	if (id.empty() || id.size() > 16)
		return false;
	return std::all_of(id.begin(), id.end(), [](unsigned char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		       (c >= '0' && c <= '9') || c == '_';
	});
}

std::string deviceNameForId(const std::string& id)
{
	return validId(id) ? "ppssmb_" + id : std::string{};
}

bool fixPath(const char* source, char* destination, size_t destinationSize)
{
	if (!source || !destination || destinationSize == 0)
		return false;
	const char* colon = std::strchr(source, ':');
	if (!colon)
		return false;
	const char* input = colon + 1;
	while (*input == '/')
		++input;

	size_t length = 0;
	bool slash = false;
	for (; *input; ++input)
	{
		if (*input == '/')
		{
			if (slash)
				continue;
			slash = true;
		}
		else
		{
			slash = false;
		}
		if (length + 1 >= destinationSize)
			return false;
		destination[length++] = *input;
	}
	while (length && destination[length - 1] == '/')
		--length;
	destination[length] = '\0';
	return true;
}

bool isRootPath(const char* path)
{
	const char* colon = path ? std::strchr(path, ':') : nullptr;
	if (!colon)
		return false;
	++colon;
	while (*colon == '/')
		++colon;
	return *colon == '\0';
}

void fillStat(struct stat* output, const struct smb2_stat_64& input)
{
	std::memset(output, 0, sizeof(*output));
	switch (input.smb2_type)
	{
	case SMB2_TYPE_FILE:
		output->st_mode = S_IFREG | 0666;
		break;
	case SMB2_TYPE_DIRECTORY:
		output->st_mode = S_IFDIR | 0777;
		break;
	case SMB2_TYPE_LINK:
		output->st_mode = S_IFLNK | 0777;
		break;
	default:
		output->st_mode = S_IFREG | 0444;
		break;
	}
	output->st_ino = input.smb2_ino;
	output->st_nlink = input.smb2_nlink ? input.smb2_nlink : 1;
	output->st_size = static_cast<off_t>(input.smb2_size);
	output->st_atime = input.smb2_atime;
	output->st_mtime = input.smb2_mtime;
	output->st_ctime = input.smb2_ctime;
	output->st_blksize = 65536;
}

std::shared_ptr<SmbMount> mountFrom(_reent* reent)
{
	auto* device = reent ? static_cast<SmbDevice*>(reent->deviceData) : nullptr;
	if (!device)
		return {};
	std::lock_guard<std::mutex> lock(s_mountMutex);
	auto mount = device->mount;
	if (!mount || mount->retired.load(std::memory_order_acquire))
		return {};
	return mount;
}

std::shared_ptr<SmbMount> mountFrom(const SmbFile* file)
{
	return file && file->lifetime ? *file->lifetime : std::shared_ptr<SmbMount>{};
}

std::shared_ptr<SmbMount> mountFrom(const SmbDir* directory)
{
	return directory && directory->lifetime ? *directory->lifetime : std::shared_ptr<SmbMount>{};
}

bool pinMount(SmbFile* file, std::shared_ptr<SmbMount> mount)
{
	file->lifetime = new (std::nothrow) std::shared_ptr<SmbMount>(std::move(mount));
	if (!file->lifetime)
		return false;
	file->mount = file->lifetime->get();
	return true;
}

bool pinMount(SmbDir* directory, std::shared_ptr<SmbMount> mount)
{
	directory->lifetime = new (std::nothrow) std::shared_ptr<SmbMount>(std::move(mount));
	if (!directory->lifetime)
		return false;
	directory->mount = directory->lifetime->get();
	return true;
}

void releaseMount(SmbFile* file)
{
	auto* lifetime = file->lifetime;
	*file = {};
	delete lifetime;
}

void releaseMount(SmbDir* directory)
{
	auto* lifetime = directory->lifetime;
	*directory = {};
	delete lifetime;
}

bool retired(const SmbMount* mount)
{
	return !mount || mount->retired.load(std::memory_order_acquire);
}

bool openFileUnlocked(SmbFile* file)
{
	// (not created or truncated again)
	const int flags = file->openedOnce ? file->flags & ~(O_CREAT | O_EXCL | O_TRUNC) : file->flags;
	file->handle = smb2_open(file->mount->context, file->path, flags);
	if (!file->handle)
		return false;
	file->openedOnce = true;
	uint64_t actual = 0;
	if (file->position && smb2_lseek(file->mount->context, file->handle, static_cast<int64_t>(file->position), SEEK_SET, &actual) < 0)
	{
		smb2_close(file->mount->context, file->handle);
		file->handle = nullptr;
	}
	return file->handle != nullptr;
}

bool replaceLostConnection(const std::shared_ptr<SmbMount>& old, std::string* error, const std::atomic_bool* cancel);

// After a dropped connection: opens the file on the share's new one, which is made here when the keeper has not yet.
bool reviveFile(SmbFile* file)
{
	const std::shared_ptr<SmbMount> old = mountFrom(file);
	std::shared_ptr<SmbMount> fresh;
	for (bool tried = false;; tried = true)
	{
		{
			std::lock_guard<std::mutex> lock(s_mountMutex);
			fresh = old->device ? old->device->mount : nullptr;
		}
		if (!fresh)
			return false;  // unmounted
		if (!fresh->lost.load(std::memory_order_acquire))
			break;
		if (tried)
			return false;
		replaceLostConnection(fresh, nullptr, &s_keeperStop);
	}
	{
		std::lock_guard<std::mutex> lock(old->ioMutex);
		ReleaseReadAheadBuffer(file);
	}
	std::lock_guard<std::mutex> lock(fresh->ioMutex);
	*file->lifetime = fresh;
	file->mount = fresh.get();
	return smbBegin(*fresh) && openFileUnlocked(file);
}

bool usable(const SmbFile* file)
{
	return file->handle && !retired(file->mount) && !file->mount->lost.load(std::memory_order_acquire);
}

int smbOpen(_reent* reent, void* state, const char* source, int flags, int)
{
	auto mount = mountFrom(reent);
	auto* file = static_cast<SmbFile*>(state);
	std::memset(file, 0, sizeof(*file));
	if (!mount)
		return fail(reent, ENODEV);
	char path[PATH_MAX]{};
	if (!fixPath(source, path, sizeof(path)))
		return fail(reent, ENAMETOOLONG);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()) || !pinMount(file, mount))
		return fail(reent, retired(mount.get()) ? ENODEV : ENOMEM);
	file->flags = flags;
	std::snprintf(file->path, sizeof(file->path), "%s", path);
	if (!smbBegin(*mount))
	{
		releaseMount(file);
		return fail(reent, ENOTCONN);
	}
	if (!openFileUnlocked(file))
	{
		const int error = smbError(*mount, 0);
		releaseMount(file);
		return fail(reent, error);
	}
	if (flags & O_APPEND)
	{
		uint64_t position = 0;
		const int64_t result = smb2_lseek(mount->context, file->handle, 0, SEEK_END, &position);
		if (result < 0)
		{
			smb2_close(mount->context, file->handle);
			releaseMount(file);
			return fail(reent, -result);
		}
		file->position = position;
	}
	reent->_errno = 0;
	return 0;
}

int smbClose(_reent* reent, void* state)
{
	auto* file = static_cast<SmbFile*>(state);
	auto mount = mountFrom(file);
	if (!mount)
		return fail(reent, EBADF);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	ReleaseReadAheadBuffer(file);
	int result = 0;
	// On a lost connection the handle goes with the context
	if (!retired(mount.get()) && file->handle && smbBegin(*mount))
	{
		result = smb2_close(mount->context, file->handle);
		// The socket failed: smb2_close freed what its queued request points at, so the context is not used again
		if (result == -1 && smb2_get_nterror(mount->context) == 0)
		{
			markSmbLost(*mount);
			result = -ENOTCONN;
		}
		else if (result < 0)
		{
			result = -smbError(*mount, result);
		}
	}
	releaseMount(file);
	if (result < 0)
		return fail(reent, -result);
	reent->_errno = 0;
	return 0;
}

// A negative result is an error's number.
ssize_t readFile(SmbFile* file, char* output, size_t length)
{
	const std::shared_ptr<SmbMount> mount = mountFrom(file);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (!usable(file))
		return -ENOTCONN;
	const size_t maximum = std::max<size_t>(1, smb2_get_max_read_size(file->mount->context));
	size_t total = 0;
	if (file->readAheadOffset < file->readAheadSize)
	{
		const size_t cached = std::min(length,
			file->readAheadSize - file->readAheadOffset);
		std::memcpy(output, file->readAhead + file->readAheadOffset, cached);
		file->readAheadOffset += cached;
		file->position += cached;
		total += cached;
		if (file->readAheadOffset == file->readAheadSize)
		{
			file->readAheadOffset = 0;
			file->readAheadSize = 0;
		}
	}
	while (total < length)
	{
		const size_t remaining = length - total;
		const size_t target = std::min(kSmbReadAheadMax,
			kSmbReadAheadMin << std::min(file->sequentialReads, 3u));
		const bool useReadAhead = remaining < target && EnsureReadAheadBuffer(file, target);
		const size_t amount = std::min(useReadAhead ? target : remaining, maximum);
		uint8_t* destination = useReadAhead ? file->readAhead : reinterpret_cast<uint8_t*>(output + total);
		int result = -ENOTCONN;
		if (smbBegin(*mount))
		{
			result = smb2_read(file->mount->context, file->handle, destination, amount);
			if (result < 0)
				result = -smbError(*mount, result);
		}
		if (result < 0)
			return total ? static_cast<ssize_t>(total) : result;
		if (result == 0)
			break;
		if (useReadAhead)
		{
			file->sequentialReads = std::min(file->sequentialReads + 1, 3u);
			file->readAheadOffset = 0;
			file->readAheadSize = static_cast<size_t>(result);
			const size_t copied = std::min(remaining, file->readAheadSize);
			std::memcpy(output + total, file->readAhead, copied);
			file->readAheadOffset = copied;
			file->position += copied;
			total += copied;
			if (file->readAheadOffset == file->readAheadSize)
			{
				file->readAheadOffset = 0;
				file->readAheadSize = 0;
			}
			break;
		}
		const size_t bytesRead = static_cast<size_t>(result);
		file->sequentialReads = 0;
		file->position += bytesRead;
		total += bytesRead;
		if (bytesRead < amount)
			break;
	}
	return static_cast<ssize_t>(total);
}

ssize_t smbRead(_reent* reent, void* state, char* output, size_t length)
{
	auto* file = static_cast<SmbFile*>(state);
	if (!mountFrom(file))
		return fail(reent, EBADF);
	ssize_t result = readFile(file, output, length);
	if (result == -ENOTCONN && reviveFile(file))
		result = readFile(file, output, length);
	if (result < 0)
		return fail(reent, static_cast<int>(-result));
	reent->_errno = 0;
	return result;
}

ssize_t smbWrite(_reent* reent, void* state, const char* input, size_t length)
{
	auto* file = static_cast<SmbFile*>(state);
	auto mount = mountFrom(file);
	if (!mount || !file->handle)
		return fail(reent, EBADF);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()))
		return fail(reent, ENODEV);
	const int synchronized = SynchronizeFilePosition(file);
	if (synchronized < 0)
		return fail(reent, -synchronized);
	const size_t maximum = std::max<size_t>(1, smb2_get_max_write_size(file->mount->context));
	size_t total = 0;
	if (length && (file->flags & O_APPEND))
	{
		uint64_t end = 0;
		const int64_t seek = smb2_lseek(file->mount->context, file->handle, 0, SEEK_END, &end);
		if (seek < 0)
			return fail(reent, -seek);
		file->position = end;
	}
	while (total < length)
	{
		const size_t amount = std::min(length - total, maximum);
		int result = -ENOTCONN;
		if (smbBegin(*mount))
		{
			result = smb2_write(file->mount->context, file->handle,
			                    reinterpret_cast<const uint8_t*>(input + total), amount);
			if (result < 0)
				result = -smbError(*mount, result);
		}
		if (result < 0)
			return total ? static_cast<ssize_t>(total) : fail(reent, -result);
		if (result == 0)
			return total ? static_cast<ssize_t>(total) : fail(reent, EIO);
		total += static_cast<size_t>(result);
		file->position += static_cast<size_t>(result);
	}
	reent->_errno = 0;
	return static_cast<ssize_t>(total);
}

off_t smbSeek(_reent* reent, void* state, off_t position, int origin)
{
	auto* file = static_cast<SmbFile*>(state);
	if (!mountFrom(file) || (!usable(file) && !reviveFile(file)))
	{
		fail(reent, ENOTCONN);
		return static_cast<off_t>(-1);
	}
	const auto mount = mountFrom(file);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	uint64_t resultPosition = 0;
	if (origin == SEEK_SET || origin == SEEK_CUR)
	{
		if (file->position > static_cast<uint64_t>(LLONG_MAX))
		{
			fail(reent, EOVERFLOW);
			return static_cast<off_t>(-1);
		}
		const int64_t base = origin == SEEK_SET ? 0 : static_cast<int64_t>(file->position);
		if (position > 0 && base > LLONG_MAX - position)
		{
			fail(reent, EOVERFLOW);
			return static_cast<off_t>(-1);
		}
		const int64_t target = base + position;
		if (target < 0)
		{
			fail(reent, EINVAL);
			return static_cast<off_t>(-1);
		}
		if (file->readAheadSize > 0)
		{
			const uint64_t cacheStart = file->position - file->readAheadOffset;
			const uint64_t cacheEnd = cacheStart + file->readAheadSize;
			if (static_cast<uint64_t>(target) >= cacheStart && static_cast<uint64_t>(target) < cacheEnd)
			{
				file->readAheadOffset = static_cast<size_t>(static_cast<uint64_t>(target) - cacheStart);
				file->position = static_cast<uint64_t>(target);
				reent->_errno = 0;
				return static_cast<off_t>(target);
			}
		}
		const int64_t result = smb2_lseek(file->mount->context, file->handle, target, SEEK_SET, &resultPosition);
		if (result < 0)
		{
			fail(reent, -result);
			return static_cast<off_t>(-1);
		}
	}
	else
	{
		const int64_t result = smb2_lseek(file->mount->context, file->handle, position, origin, &resultPosition);
		if (result < 0)
		{
			fail(reent, -result);
			return static_cast<off_t>(-1);
		}
	}
	if (resultPosition > static_cast<uint64_t>(LLONG_MAX))
	{
		fail(reent, EOVERFLOW);
		return static_cast<off_t>(-1);
	}
	file->readAheadOffset = 0;
	file->readAheadSize = 0;
	file->sequentialReads = 0;
	file->position = resultPosition;
	reent->_errno = 0;
	return static_cast<off_t>(resultPosition);
}

int smbFstat(_reent* reent, void* state, struct stat* output)
{
	auto* file = static_cast<SmbFile*>(state);
	if (!mountFrom(file) || !output)
		return fail(reent, EBADF);
	if (!usable(file) && !reviveFile(file))
		return fail(reent, ENOTCONN);
	const auto mount = mountFrom(file);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	struct smb2_stat_64 info{};
	const int result = smb2_fstat(file->mount->context, file->handle, &info);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	fillStat(output, info);
	reent->_errno = 0;
	return 0;
}

int smbStat(_reent* reent, const char* source, struct stat* output)
{
	auto mount = mountFrom(reent);
	if (!mount || !output)
		return fail(reent, EINVAL);
	if (isRootPath(source))
	{
		std::memset(output, 0, sizeof(*output));
		output->st_mode = S_IFDIR | 0777;
		output->st_nlink = 1;
		reent->_errno = 0;
		return 0;
	}
	char path[PATH_MAX]{};
	if (!fixPath(source, path, sizeof(path)))
		return fail(reent, ENAMETOOLONG);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()) || !mount->context)
		return fail(reent, ENODEV);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	struct smb2_stat_64 info{};
	const int result = smb2_stat(mount->context, path, &info);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	fillStat(output, info);
	reent->_errno = 0;
	return 0;
}

template <typename Operation>
int pathOperation(_reent* reent, const char* source, Operation operation)
{
	auto mount = mountFrom(reent);
	if (!mount)
		return fail(reent, ENODEV);
	char path[PATH_MAX]{};
	if (!fixPath(source, path, sizeof(path)))
		return fail(reent, ENAMETOOLONG);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()) || !mount->context)
		return fail(reent, ENODEV);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	const int result = operation(mount.get(), path);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	reent->_errno = 0;
	return 0;
}

int smbUnlink(_reent* reent, const char* path)
{
	return pathOperation(reent, path, [](SmbMount* mount, const char* fixed) {
		return smb2_unlink(mount->context, fixed);
	});
}

int smbMkdir(_reent* reent, const char* path, int)
{
	return pathOperation(reent, path, [](SmbMount* mount, const char* fixed) {
		return smb2_mkdir(mount->context, fixed);
	});
}

int smbRmdir(_reent* reent, const char* path)
{
	return pathOperation(reent, path, [](SmbMount* mount, const char* fixed) {
		return smb2_rmdir(mount->context, fixed);
	});
}

int smbRename(_reent* reent, const char* source, const char* destination)
{
	auto mount = mountFrom(reent);
	if (!mount)
		return fail(reent, ENODEV);
	char oldPath[PATH_MAX]{}, newPath[PATH_MAX]{};
	if (!fixPath(source, oldPath, sizeof(oldPath)) ||
	    !fixPath(destination, newPath, sizeof(newPath)))
		return fail(reent, ENAMETOOLONG);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()) || !mount->context)
		return fail(reent, ENODEV);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	const int result = smb2_rename(mount->context, oldPath, newPath);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	reent->_errno = 0;
	return 0;
}

DIR_ITER* smbDirOpen(_reent* reent, DIR_ITER* state, const char* source)
{
	auto mount = mountFrom(reent);
	auto* directory = state ? static_cast<SmbDir*>(state->dirStruct) : nullptr;
	if (!mount || !directory)
	{
		fail(reent, EINVAL);
		return nullptr;
	}
	std::memset(directory, 0, sizeof(*directory));
	char path[PATH_MAX]{};
	if (!fixPath(source, path, sizeof(path)))
	{
		fail(reent, ENAMETOOLONG);
		return nullptr;
	}
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()) || !pinMount(directory, mount))
	{
		fail(reent, retired(mount.get()) ? ENODEV : ENOMEM);
		return nullptr;
	}
	if (!smbBegin(*mount))
	{
		releaseMount(directory);
		fail(reent, ENOTCONN);
		return nullptr;
	}
	directory->handle = smb2_opendir(mount->context, path);
	if (!directory->handle)
	{
		int error = ENOTCONN;
		if (smb2_get_nterror(mount->context) != 0)
			error = smbError(*mount, 0);
		else
			markSmbLost(*mount);  // as in smbClose
		releaseMount(directory);
		fail(reent, error);
		return nullptr;
	}
	directory->entries = new (std::nothrow) std::vector<SmbDir::CachedEntry>();
	if (!directory->entries)
	{
		smb2_closedir(mount->context, directory->handle);
		releaseMount(directory);
		fail(reent, ENOMEM);
		return nullptr;
	}
	while (const struct smb2dirent* entry = smb2_readdir(mount->context, directory->handle))
	{
		SmbDir::CachedEntry cached{};
		std::snprintf(cached.name, sizeof(cached.name), "%s", entry->name);
		fillStat(&cached.info, entry->st);
		directory->entries->push_back(cached);
	}
	directory->index = 0;
	reent->_errno = 0;
	return state;
}

int smbDirReset(_reent* reent, DIR_ITER* state)
{
	auto* directory = state ? static_cast<SmbDir*>(state->dirStruct) : nullptr;
	auto mount = mountFrom(directory);
	if (!mount || !directory->handle || !directory->entries)
		return fail(reent, EBADF);
	if (retired(mount.get()))
		return fail(reent, ENODEV);
	directory->index = 0;
	reent->_errno = 0;
	return 0;
}

int smbDirNext(_reent* reent, DIR_ITER* state, char* name, struct stat* output)
{
	auto* directory = state ? static_cast<SmbDir*>(state->dirStruct) : nullptr;
	auto mount = mountFrom(directory);
	if (!mount || !directory->handle || !directory->entries || !name || !output)
		return fail(reent, EBADF);
	if (retired(mount.get()))
		return fail(reent, ENODEV);
	if (directory->index >= directory->entries->size())
		return fail(reent, ENOENT);
	const SmbDir::CachedEntry& entry = (*directory->entries)[directory->index++];
	std::snprintf(name, NAME_MAX, "%s", entry.name);
	*output = entry.info;
	reent->_errno = 0;
	return 0;
}

int smbDirClose(_reent* reent, DIR_ITER* state)
{
	auto* directory = state ? static_cast<SmbDir*>(state->dirStruct) : nullptr;
	auto mount = mountFrom(directory);
	if (!mount)
		return fail(reent, EBADF);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (!retired(mount.get()) && directory->handle)
		smb2_closedir(mount->context, directory->handle);
	delete directory->entries;
	releaseMount(directory);
	reent->_errno = 0;
	return 0;
}

int smbStatvfs(_reent* reent, const char* source, struct statvfs* output)
{
	auto mount = mountFrom(reent);
	if (!mount || !output)
		return fail(reent, EINVAL);
	char path[PATH_MAX]{};
	if (!fixPath(source, path, sizeof(path)))
		return fail(reent, ENAMETOOLONG);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()) || !mount->context)
		return fail(reent, ENODEV);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	struct smb2_statvfs info{};
	const int result = smb2_statvfs(mount->context, path, &info);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	std::memset(output, 0, sizeof(*output));
	output->f_bsize = info.f_bsize;
	output->f_frsize = info.f_frsize;
	output->f_blocks = info.f_blocks;
	output->f_bfree = info.f_bfree;
	output->f_bavail = info.f_bavail;
	output->f_files = info.f_files;
	output->f_ffree = info.f_ffree;
	output->f_favail = info.f_favail;
	output->f_fsid = info.f_fsid;
	output->f_flag = info.f_flag;
	output->f_namemax = info.f_namemax;
	reent->_errno = 0;
	return 0;
}

int smbTruncate(_reent* reent, void* state, off_t length)
{
	auto* file = static_cast<SmbFile*>(state);
	auto mount = mountFrom(file);
	if (!mount || !file->handle)
		return fail(reent, EBADF);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()))
		return fail(reent, ENODEV);
	const int synchronized = SynchronizeFilePosition(file);
	if (synchronized < 0)
		return fail(reent, -synchronized);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	const int result = smb2_ftruncate(file->mount->context, file->handle, length);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	reent->_errno = 0;
	return 0;
}

int smbSync(_reent* reent, void* state)
{
	auto* file = static_cast<SmbFile*>(state);
	auto mount = mountFrom(file);
	if (!mount || !file->handle)
		return fail(reent, EBADF);
	std::lock_guard<std::mutex> lock(mount->ioMutex);
	if (retired(mount.get()))
		return fail(reent, ENODEV);
	if (!smbBegin(*mount))
		return fail(reent, ENOTCONN);
	const int result = smb2_fsync(file->mount->context, file->handle);
	if (result < 0)
		return fail(reent, smbError(*mount, result));
	reent->_errno = 0;
	return 0;
}

struct SmbConnectResult
{
	bool complete = false;
	int status = -ECONNABORTED;
};

void smbConnected(smb2_context*, int status, void*, void* privateData)
{
	auto* result = static_cast<SmbConnectResult*>(privateData);
	result->status = status;
	result->complete = true;
}

// A new connection to the share, or null with the reason.
std::shared_ptr<SmbMount> connectSmb(const SmbShare& share, std::string* error, const std::atomic_bool* cancel, bool* refused = nullptr)
{
	// Before the mount: destroying its context ends a pending connect, which writes here
	SmbConnectResult connection;
	auto mount = std::make_shared<SmbMount>();
	mount->config = share;
	{
		std::lock_guard<std::mutex> lock(s_smbContextMutex);
		mount->context = smb2_init_context();
	}
	if (!mount->context)
	{
		if (error)
			*error = "Could not create the SMB client";
		return {};
	}
	smb2_set_security_mode(mount->context, SMB2_NEGOTIATE_SIGNING_ENABLED);
	smb2_set_timeout(mount->context, 6);
	if (!share.user.empty())
		smb2_set_user(mount->context, share.user.c_str());
	if (!share.password.empty())
		smb2_set_password(mount->context, share.password.c_str());
	if (!share.domain.empty())
		smb2_set_domain(mount->context, share.domain.c_str());
	int connected = smb2_connect_share_async(mount->context, share.server.c_str(), share.share.c_str(),
	                                         share.user.empty() ? nullptr : share.user.c_str(),
	                                         smbConnected, &connection);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
	auto lastAddress = std::chrono::steady_clock::now();
	while (connected >= 0 && !connection.complete)
	{
		if (cancel && cancel->load(std::memory_order_relaxed))
		{
			if (error)
				*error = "Connection cancelled";
			return {};
		}
		if (std::chrono::steady_clock::now() >= deadline)
		{
			if (error)
				*error = "Connection timed out";
			return {};
		}
		// libsmb2 tries the server's addresses side by side, a socket each, and the next one when the time it gives is up
		size_t socketCount = 0;
		int nextAddressMs = -1;
		const t_socket* sockets = smb2_get_fds(mount->context, &socketCount, &nextAddressMs);
		const short events = static_cast<short>(smb2_which_events(mount->context));
		std::array<pollfd, 8> descriptors{};
		const size_t count = std::min(socketCount, descriptors.size());
		for (size_t index = 0; index < count; ++index)
		{
			descriptors[index].fd = sockets[index];
			descriptors[index].events = events;
		}
		if (count == 0)
		{
			svcSleepThread(50'000'000LL);
			continue;
		}
		const int polled = ::poll(descriptors.data(), static_cast<nfds_t>(count), 100);
		if (polled < 0)
		{
			if (errno == EINTR)
				continue;
			connected = -errno;
			break;
		}
		if (polled == 0)
		{
			const auto now = std::chrono::steady_clock::now();
			if (nextAddressMs >= 0 && now - lastAddress >= std::chrono::milliseconds(nextAddressMs))
			{
				lastAddress = now;
				if (smb2_service_fd(mount->context, -1, 0) < 0)
				{
					connected = -EIO;
					break;
				}
			}
			continue;
		}
		for (size_t index = 0; index < count && !connection.complete; ++index)
		{
			if (descriptors[index].revents == 0)
				continue;
			if (smb2_service_fd(mount->context, descriptors[index].fd, descriptors[index].revents) < 0)
			{
				connected = -EIO;
				break;
			}
		}
	}
	if (connected >= 0)
		connected = connection.status;
	if (connected < 0)
	{
		if (error)
		{
			const char* detail = smb2_get_error(mount->context);
			*error = detail && *detail ? detail : "Could not connect to the SMB share";
		}
		// The server answered: another attempt would fail as well
		const auto status = static_cast<uint32_t>(smb2_get_nterror(mount->context));
		if (refused)
			*refused = status != 0 && status != SMB2_STATUS_IO_TIMEOUT && status != SMB2_STATUS_CANCELLED && status != SMB2_STATUS_SHUTDOWN;
		return {};
	}
	mount->connected = true;
	mount->serial = ++s_smbConnections;
	return mount;
}

void notifyStorageChanged()
{
	std::lock_guard<std::mutex> lock(s_usbCallbackMutex);
	if (s_usbCallback)
		s_usbCallback(s_usbCallbackData);
}

// With the mounts' mutex held.
std::shared_ptr<SmbMount> findUnlocked(const std::string& id)
{
	const auto it = std::find_if(s_smbMounts.begin(), s_smbMounts.end(), [&](const auto& mount) { return mount->config.id == id; });
	return it == s_smbMounts.end() ? nullptr : *it;
}

// With the mounts' mutex held: gives a share its paths.
bool registerUnlocked(std::shared_ptr<SmbMount> mount)
{
	auto device = std::make_unique<SmbDevice>();
	device->deviceName = deviceNameForId(mount->config.id);
	device->rootPath = device->deviceName + ":/";
	device->mount = mount;
	devoptab_t& devoptab = device->devoptab;
	devoptab.name = device->deviceName.c_str();
	devoptab.structSize = sizeof(SmbFile);
	devoptab.open_r = smbOpen;
	devoptab.close_r = smbClose;
	devoptab.write_r = smbWrite;
	devoptab.read_r = smbRead;
	devoptab.seek_r = smbSeek;
	devoptab.fstat_r = smbFstat;
	devoptab.stat_r = smbStat;
	devoptab.lstat_r = smbStat;
	devoptab.unlink_r = smbUnlink;
	devoptab.rename_r = smbRename;
	devoptab.mkdir_r = smbMkdir;
	devoptab.rmdir_r = smbRmdir;
	devoptab.dirStateSize = sizeof(SmbDir);
	devoptab.diropen_r = smbDirOpen;
	devoptab.dirreset_r = smbDirReset;
	devoptab.dirnext_r = smbDirNext;
	devoptab.dirclose_r = smbDirClose;
	devoptab.statvfs_r = smbStatvfs;
	devoptab.ftruncate_r = smbTruncate;
	devoptab.fsync_r = smbSync;
	devoptab.deviceData = device.get();
	mount->device = device.get();
	if (AddDevice(&devoptab) < 0)
		return false;
	s_smbDevices.emplace_back(std::move(device));
	s_smbMounts.emplace_back(std::move(mount));
	return true;
}

// With the mounts' mutex held: the share's paths and open files are at their end.
void retireUnlocked(SmbMount& mount)
{
	mount.retired.store(true, std::memory_order_release);
	if (mount.device)
	{
		mount.device->mount.reset();
		RemoveDevice(mount.device->rootPath.c_str());
	}
}

// Closes the connections of unmounted shares. A callback still running on one keeps it until it returns.
void closeUnmountedSmb()
{
	std::vector<std::shared_ptr<SmbMount>> closing;
	{
		std::lock_guard<std::mutex> lock(s_mountMutex);
		closing.swap(s_smbClosing);
	}
}

// Connects a lost share again, in place of the old connection under the same name so its paths stay valid.
// False when it could not, or when the share was unmounted or edited meanwhile.
bool replaceLostConnection(const std::shared_ptr<SmbMount>& old, std::string* error, const std::atomic_bool* cancel)
{
	bool refused = false;
	auto fresh = connectSmb(old->config, error, cancel, &refused);
	std::lock_guard<std::mutex> lock(s_mountMutex);
	const auto found = std::find(s_smbMounts.begin(), s_smbMounts.end(), old);
	if (found == s_smbMounts.end() || old->retired.load(std::memory_order_acquire) || !old->device)
	{
		if (fresh)
		{
			s_smbClosing.push_back(std::move(fresh));
			if (error)
				*error = "Connection cancelled";
		}
		return false;
	}
	if (!fresh)
	{
		old->refused.store(refused && !old->serial, std::memory_order_release);
		return false;
	}
	fresh->device = old->device;
	old->retired.store(true, std::memory_order_release);
	old->device->mount = fresh;
	*found = std::move(fresh);
	s_smbClosing.push_back(old);
	return true;
}

// Reconnects a share whose connection dropped (found by a failed request, or by an echo to an idle share
// every 30 s) at once, then after 5, 10, 20 and 40 s, then every 60 s.
void keeperLoop()
{
	struct Retry
	{
		std::weak_ptr<SmbMount> mount;
		size_t tries = 0;
		std::chrono::steady_clock::time_point next{};
	};
	constexpr std::array<int, 5> kRetryDelays{5, 10, 20, 40, 60};
	std::unordered_map<std::string, Retry> retries;
	auto nextPing = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	for (;;)
	{
		{
			std::unique_lock<std::mutex> lock(s_keeperMutex);
			s_keeperWake.wait_for(lock, std::chrono::seconds(2), [] {
				return s_keeperKick || s_keeperStop.load(std::memory_order_acquire);
			});
			s_keeperKick = false;
		}
		if (s_keeperStop.load(std::memory_order_acquire))
			return;
		closeUnmountedSmb();

		const auto now = std::chrono::steady_clock::now();
		const bool ping = now >= nextPing;
		if (ping)
			nextPing = now + std::chrono::seconds(30);
		std::vector<std::shared_ptr<SmbMount>> mounts;
		{
			std::lock_guard<std::mutex> lock(s_mountMutex);
			mounts = s_smbMounts;
		}
		for (const auto& mount : mounts)
		{
			if (ping && !mount->lost.load(std::memory_order_acquire))
			{
				// One in use finds out by itself
				std::unique_lock<std::mutex> ioLock(mount->ioMutex, std::try_to_lock);
				if (ioLock.owns_lock() && smbBegin(*mount) && smb2_echo(mount->context) < 0)
					markSmbLost(*mount);
			}
			if (!mount->lost.load(std::memory_order_acquire) || mount->refused.load(std::memory_order_acquire) || retired(mount.get()))
				continue;
			Retry& retry = retries[mount->config.id];
			if (retry.mount.lock() != mount)
				retry = {mount, 0, now};
		}
		bool reconnected = false;
		for (auto it = retries.begin(); it != retries.end();)
		{
			Retry& retry = it->second;
			const auto mount = retry.mount.lock();
			// Connected again, unmounted or replaced meanwhile
			if (!mount || std::find(mounts.begin(), mounts.end(), mount) == mounts.end() ||
			    !mount->lost.load(std::memory_order_acquire) || mount->refused.load(std::memory_order_acquire))
			{
				it = retries.erase(it);
				continue;
			}
			if (std::chrono::steady_clock::now() < retry.next)
			{
				++it;
				continue;
			}
			if (s_keeperStop.load(std::memory_order_acquire))
				return;
			if (replaceLostConnection(mount, nullptr, &s_keeperStop))
			{
				reconnected = true;
				it = retries.erase(it);
				continue;
			}
			retry.next = std::chrono::steady_clock::now() + std::chrono::seconds(kRetryDelays[std::min(retry.tries, kRetryDelays.size() - 1)]);
			if (retry.tries < kRetryDelays.size() - 1)
				++retry.tries;
			++it;
		}
		mounts.clear();
		if (reconnected)
			notifyStorageChanged();
	}
}

// False when storage is shutting down.
bool ensureKeeper()
{
	std::lock_guard<std::mutex> lock(s_keeperMutex);
	if (s_keeperStop.load(std::memory_order_acquire))
		return false;
	if (!s_keeper.joinable())
		s_keeper = std::thread(keeperLoop);
	return true;
}

void kickKeeper()
{
	{
		std::lock_guard<std::mutex> lock(s_keeperMutex);
		s_keeperKick = true;
	}
	s_keeperWake.notify_one();
}

} // namespace

bool ListFolder(const Path& path, std::vector<File::FileInfo>* entries, const std::atomic_bool* cancel)
{
	DIR* folder = opendir(path.c_str());
	if (!folder)
		return false;
	// readdir() keeps only the type of what the device tells, and has too little room for the longest names of an NTFS drive.
	const devoptab_t* device = devoptab_list[folder->dirData->device];
	_reent* reent = _REENT;
	std::vector<char> name(4096);
	bool complete = false;
	while (!cancel || !cancel->load(std::memory_order_relaxed))
	{
		struct stat info{};
		reent->deviceData = device->deviceData;
		reent->_errno = 0;
		if (device->dirnext_r(reent, folder->dirData, name.data(), &info) != 0)
		{
			complete = reent->_errno == ENOENT;
			break;
		}
		if (!std::strcmp(name.data(), ".") || !std::strcmp(name.data(), ".."))
			continue;
		File::FileInfo entry;
		entry.name = name.data();
		entry.fullName = path / entry.name;
		entry.exists = true;
		entry.isDirectory = S_ISDIR(info.st_mode);
		entry.size = entry.isDirectory ? 0 : static_cast<uint64_t>(info.st_size);
		entries->push_back(std::move(entry));
	}
	closedir(folder);
	return complete;
}

bool RemoveTree(const Path& path, const std::atomic_bool* cancel)
{
	struct stat info{};
	if (lstat(path.c_str(), &info) != 0)
		return errno == ENOENT;
	if (!S_ISDIR(info.st_mode))
		return unlink(path.c_str()) == 0;
	std::vector<File::FileInfo> entries;
	if (!ListFolder(path, &entries, cancel))
		return false;
	for (const auto& entry : entries)
		if ((cancel && cancel->load(std::memory_order_relaxed)) ||
		    (entry.isDirectory ? !RemoveTree(entry.fullName, cancel) : unlink(entry.fullName.c_str()) != 0))
			return false;
	return rmdir(path.c_str()) == 0;
}

bool RenameOver(const Path& source, const Path& destination)
{
	const std::string backup = destination.ToString() + kReplacedSuffix;
	struct stat info{};
	const bool existed = stat(destination.c_str(), &info) == 0;
	if (existed)
	{
		unlink(backup.c_str());
		if (rename(destination.c_str(), backup.c_str()) != 0)
			return false;
	}
	if (rename(source.c_str(), destination.c_str()) != 0)
	{
		if (existed)
			rename(backup.c_str(), destination.c_str());
		return false;
	}
	if (existed)
		unlink(backup.c_str());
	return true;
}

std::string SmbRootPath(const std::string& id)
{
	const std::string deviceName = deviceNameForId(id);
	return deviceName.empty() ? std::string{} : deviceName + ":/";
}

std::string SmbBrowsePath(const SmbShare& share)
{
	std::string result = SmbRootPath(share.id);
	if (result.empty() || share.path.empty())
		return result;
	std::string path = share.path;
	std::replace(path.begin(), path.end(), '\\', '/');
	while (!path.empty() && path.front() == '/')
		path.erase(path.begin());
	while (!path.empty() && path.back() == '/')
		path.pop_back();
	return path.empty() ? result : result + path;
}

bool InitializeUsb(std::string* error)
{
	std::lock_guard<std::mutex> initLock(s_usbInitMutex);
	if (s_usbInitialized.load(std::memory_order_acquire))
		return true;

	// The callback before the start, for a drive that is plugged in already. The flags are for NTFS drives.
	usbHsFsSetFileSystemMountFlags(UsbHsFsMountFlags_ReplayJournal | UsbHsFsMountFlags_ShowHiddenFiles);
	usbHsFsSetPopulateCallback(usbStatusChanged, nullptr);
	const Result result = usbHsFsInitialize(0);
	if (R_FAILED(result))
	{
		usbHsFsSetPopulateCallback(nullptr, nullptr);
		if (error)
		{
			char message[64];
			std::snprintf(message, sizeof(message), "USB initialization failed (0x%08x)", result);
			*error = message;
		}
		return false;
	}
	s_usbInitialized.store(true, std::memory_order_release);
	return true;
}

std::vector<Location> ListUsbLocations()
{
	std::vector<Location> locations;
	std::lock_guard<std::mutex> lock(s_usbMutex);
	for (const auto& device : s_usbDevices)
		if (device.name[0])
			locations.emplace_back(makeUsbLocation(device));
	return locations;
}

std::string ResolveUsbPath(const std::string& id)
{
	for (const auto& location : ListUsbLocations())
		if (location.id == id)
			return location.path;
	return {};
}

void SetUsbStatusCallback(UsbStatusCallback callback, void* userData)
{
	std::lock_guard<std::mutex> lock(s_usbCallbackMutex);
	s_usbCallback = callback;
	s_usbCallbackData = callback ? userData : nullptr;
}

bool SafelyEjectUsb(const std::string& id, std::string* error)
{
	UsbHsFsDevice target{};
	bool found = false;
	{
		std::lock_guard<std::mutex> lock(s_usbMutex);
		const auto it = std::find_if(s_usbDevices.begin(), s_usbDevices.end(), [&](const auto& device) { return usbVolumeId(device) == id; });
		if (it != s_usbDevices.end())
		{
			target = *it;
			found = true;
		}
	}
	if (!found)
	{
		if (error)
			*error = "The USB drive is no longer connected";
		return false;
	}
	// A file being closed can hold it for a moment
	bool unmounted = false;
	for (int attempt = 0; attempt < 4 && !unmounted; ++attempt)
	{
		if (attempt)
			svcSleepThread(50'000'000LL);
		unmounted = usbHsFsUnmountDevice(&target, true);
	}
	if (!unmounted && error)
		*error = "Could not safely eject the USB drive; close files using it and try again";
	return unmounted;
}

bool MountSmb(const SmbShare& share, std::string* error, const std::atomic_bool* cancel)
{
	if (!validId(share.id) || share.server.empty() || share.share.empty())
	{
		if (error)
			*error = "SMB share settings are incomplete";
		return false;
	}
	std::shared_ptr<SmbMount> mounted;
	{
		std::lock_guard<std::mutex> lock(s_mountMutex);
		for (const auto& mount : s_smbMounts)
			if (mount->config.id == share.id)
				mounted = mount;
	}
	if (mounted)
	{
		if (mounted->lost.load(std::memory_order_acquire) && !replaceLostConnection(mounted, error, cancel))
			return IsSmbMounted(share.id);
	}
	else
	{
		auto mount = connectSmb(share, error, cancel);
		if (!mount)
			return false;
		std::lock_guard<std::mutex> lock(s_mountMutex);
		if (!findUnlocked(share.id) && !registerUnlocked(std::move(mount)))
		{
			if (error)
				*error = "No free filesystem slot is available for the SMB share";
			return false;
		}
	}
	ensureKeeper();
	notifyStorageChanged();
	return true;
}

void ConnectSmbInBackground(const SmbShare& share)
{
	if (!validId(share.id) || share.server.empty() || share.share.empty())
		return;
	{
		std::lock_guard<std::mutex> lock(s_mountMutex);
		if (findUnlocked(share.id))
			return;
		// (as if its connection had dropped)
		auto mount = std::make_shared<SmbMount>();
		mount->config = share;
		mount->lost = true;
		if (!registerUnlocked(std::move(mount)))
			return;
	}
	if (ensureKeeper())
		kickKeeper();
}

void UnmountSmb(const std::string& id)
{
	{
		std::lock_guard<std::mutex> lock(s_mountMutex);
		const auto iterator = std::find_if(s_smbMounts.begin(), s_smbMounts.end(), [&](const auto& mount) { return mount->config.id == id; });
		if (iterator == s_smbMounts.end())
			return;
		retireUnlocked(**iterator);
		s_smbClosing.push_back(std::move(*iterator));
		s_smbMounts.erase(iterator);
	}
	if (ensureKeeper())
		kickKeeper();
	else
		closeUnmountedSmb();
}

uint64_t SmbConnection(const std::string& id)
{
	std::lock_guard<std::mutex> lock(s_mountMutex);
	const auto mount = findUnlocked(id);
	return mount ? mount->serial : 0;
}

bool IsSmbMounted(const std::string& id)
{
	std::lock_guard<std::mutex> lock(s_mountMutex);
	// Not one whose connection dropped, until it is connected again
	const auto mount = findUnlocked(id);
	return mount && !mount->lost.load(std::memory_order_acquire);
}

void Shutdown()
{
	SetUsbStatusCallback(nullptr, nullptr);
	// The keeper first: a reconnect it is making stops at once
	{
		std::thread keeper;
		{
			std::lock_guard<std::mutex> lock(s_keeperMutex);
			s_keeperStop.store(true, std::memory_order_release);
			keeper = std::move(s_keeper);
		}
		s_keeperWake.notify_all();
		if (keeper.joinable())
			keeper.join();
	}
	std::vector<std::shared_ptr<SmbMount>> mounts;
	{
		std::lock_guard<std::mutex> lock(s_mountMutex);
		for (auto& mount : s_smbMounts)
			retireUnlocked(*mount);
		mounts.swap(s_smbMounts);
		mounts.insert(mounts.end(), s_smbClosing.begin(), s_smbClosing.end());
		s_smbClosing.clear();
	}
	for (const auto& mount : mounts)
	{
		std::lock_guard<std::mutex> ioLock(mount->ioMutex);
		mount->closeConnection();
	}
	if (s_usbInitialized)
	{
		usbHsFsSetPopulateCallback(nullptr, nullptr);
		usbHsFsExit();
		s_usbInitialized = false;
	}
}
} // namespace SwitchStorage
