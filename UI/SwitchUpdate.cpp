// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "ppsspp_config.h"

#if PPSSPP_PLATFORM(SWITCH)

#include <switch.h>
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "Common/StringUtils.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"
#include "UI/SwitchUpdate.h"

namespace {

constexpr char LATEST_RELEASE_URL[] = "https://api.github.com/repos/NaGaa95/ppsspp-nx/releases/latest";
constexpr size_t MAX_RELEASE_RESPONSE = 2 * 1024 * 1024;
// Attempts in a row that bring nothing, before a download that keeps being cut off is given up
constexpr int MAXIMUM_ATTEMPTS = 8;

std::string executablePath_;
bool installPending_ = false;

using UpdateState = SwitchUpdateState;
using ReleaseInfo = SwitchReleaseInfo;
using UpdateSnapshot = SwitchUpdateSnapshot;

bool StartsWith(std::string_view value, std::string_view prefix) {
	return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

std::string Lower(std::string value) {
	std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
		return (char)std::tolower(c);
	});
	return value;
}

int HexDigit(char value) {
	if (value >= '0' && value <= '9')
		return value - '0';
	if (value >= 'a' && value <= 'f')
		return value - 'a' + 10;
	if (value >= 'A' && value <= 'F')
		return value - 'A' + 10;
	return -1;
}

struct MemoryDownload {
	std::string data;
	size_t limit = 0;
	std::atomic<bool> *cancel = nullptr;
};

size_t MemoryWrite(void *pointer, size_t size, size_t count, void *userdata) {
	if (count != 0 && size > std::numeric_limits<size_t>::max() / count)
		return 0;
	size_t bytes = size * count;
	auto &download = *(MemoryDownload *)userdata;
	if (download.cancel->load(std::memory_order_relaxed) || bytes > download.limit - download.data.size())
		return 0;
	download.data.append((const char *)pointer, bytes);
	return bytes;
}

int TransferProgress(void *cancel, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	return ((std::atomic<bool> *)cancel)->load(std::memory_order_relaxed) ? 1 : 0;
}

void SetCommonCurlOptions(CURL *curl, std::atomic<bool> *cancel) {
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "PPSSPP-nx-Updater/" PPSSPP_SWITCH_RELEASE_VERSION);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, TransferProgress);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);
#if LIBCURL_VERSION_NUM >= 0x075500
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
}

bool FetchLatestRelease(std::atomic<bool> *cancel, ReleaseInfo *release, std::string *error) {
	CURL *curl = curl_easy_init();
	if (!curl) {
		*error = "Could not initialize the network request.";
		return false;
	}
	MemoryDownload download{{}, MAX_RELEASE_RESPONSE, cancel};
	char curlError[CURL_ERROR_SIZE]{};
	curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
	headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
	curl_easy_setopt(curl, CURLOPT_URL, LATEST_RELEASE_URL);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, MemoryWrite);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &download);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
	curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)MAX_RELEASE_RESPONSE);
	curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curlError);
	SetCommonCurlOptions(curl, cancel);
	CURLcode result = curl_easy_perform(curl);
	long responseCode = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &responseCode);
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);
	if (cancel->load(std::memory_order_relaxed)) {
		*error = "Update check cancelled.";
		return false;
	}
	if (result != CURLE_OK) {
		*error = curlError[0] ? curlError : curl_easy_strerror(result);
		return false;
	}
	if (responseCode == 404) {
		*error = "No published release is available yet.";
		return false;
	}
	if (responseCode == 403) {
		*error = "GitHub refused the request or its anonymous rate limit was reached.";
		return false;
	}
	if (responseCode < 200 || responseCode >= 300) {
		*error = "GitHub returned HTTP " + std::to_string(responseCode) + ".";
		return false;
	}
	return SwitchUpdate_ParseRelease(download.data, release, error);
}

bool ParseSHA256(const std::string &digest, std::array<u8, SHA256_HASH_SIZE> *output) {
	constexpr std::string_view prefix = "sha256:";
	if (digest.size() != prefix.size() + SHA256_HASH_SIZE * 2 || !StartsWith(Lower(digest), prefix))
		return false;
	for (size_t index = 0; index < output->size(); ++index) {
		int high = HexDigit(digest[prefix.size() + index * 2]);
		int low = HexDigit(digest[prefix.size() + index * 2 + 1]);
		if (high < 0 || low < 0)
			return false;
		(*output)[index] = (u8)((high << 4) | low);
	}
	return true;
}

// Whether an NRO is built for this console: libounce programs carry an "OUN0" record after the MOD0 header naming
// their platform (1 Switch, 2 Switch 2); libnx programs have none.
bool TargetsThisConsole(FILE *file, const NroStart &start, const NroHeader &header) {
	constexpr u32 MOD0_MAGIC = 0x30444F4D;
	constexpr u32 OUN0_MAGIC = 0x304E554F;
	constexpr u32 LNY_PREFIX = 0x594E4C;
	constexpr size_t RECORDS_OFFSET = 0x1C;
	constexpr size_t RECORD_SIZE = 0xC;
	std::array<u32, (RECORDS_OFFSET + 8 * RECORD_SIZE) / sizeof(u32)> mod0{};
	u32 platform = 0;
	if (start.mod_offset < header.size && std::fseek(file, start.mod_offset, SEEK_SET) == 0) {
		const size_t available = std::min<size_t>(sizeof(mod0), header.size - start.mod_offset);
		const size_t words = std::fread(mod0.data(), 1, available, file) / sizeof(u32);
		if (words > RECORDS_OFFSET / sizeof(u32) && mod0[0] == MOD0_MAGIC) {
			for (size_t word = RECORDS_OFFSET / sizeof(u32); word + 1 < words; word += RECORD_SIZE / sizeof(u32)) {
				if (mod0[word] == OUN0_MAGIC) {
					platform = mod0[word + 1];
					break;
				}
				if ((mod0[word] & 0xFFFFFF) != LNY_PREFIX)
					break;
			}
		}
	}
#if defined(__SWITCH2__)
	return platform == 2;
#else
	return platform != 2;
#endif
}

bool ValidNRO(const std::string &path, uint64_t expectedSize) {
	struct stat fileStat{};
	if (stat(path.c_str(), &fileStat) != 0 || fileStat.st_size <= 0 ||
		(expectedSize != 0 && (uint64_t)fileStat.st_size != expectedSize)) {
		return false;
	}
	FILE *file = std::fopen(path.c_str(), "rb");
	if (!file)
		return false;
	NroStart start{};
	NroHeader header{};
	bool read = std::fread(&start, 1, sizeof(start), file) == sizeof(start) &&
		std::fread(&header, 1, sizeof(header), file) == sizeof(header);
	const bool valid = read && header.magic == NROHEADER_MAGIC && header.size >= sizeof(start) + sizeof(header) &&
		header.size <= (u64)fileStat.st_size && TargetsThisConsole(file, start, header);
	std::fclose(file);
	if (!valid) {
		return false;
	}
	for (const auto &segment : header.segments) {
		if (segment.file_off > header.size || segment.size > header.size - segment.file_off)
			return false;
	}
	return true;
}

struct FileDownload {
	FILE *file = nullptr;
	Sha256Context hash{};
	uint64_t written = 0;
	uint64_t maximum = 0;
	bool writeFailed = false;
	std::atomic<bool> *cancel = nullptr;
	std::atomic<uint64_t> *downloaded = nullptr;

	void Restart() {
		std::fseek(file, 0, SEEK_SET);
		sha256ContextCreate(&hash);
		written = 0;
	}
};

size_t FileWrite(void *pointer, size_t size, size_t count, void *userdata) {
	if (count != 0 && size > std::numeric_limits<size_t>::max() / count)
		return 0;
	size_t bytes = size * count;
	auto &download = *(FileDownload *)userdata;
	if (download.cancel->load(std::memory_order_relaxed) || bytes > download.maximum - download.written ||
		std::fwrite(pointer, 1, bytes, download.file) != bytes) {
		download.writeFailed = true;
		return 0;
	}
	sha256ContextUpdate(&download.hash, pointer, bytes);
	download.written += bytes;
	download.downloaded->store(download.written, std::memory_order_relaxed);
	return bytes;
}

enum class Attempt {
	COMPLETE,
	INTERRUPTED,  // worth another one
	FAILED,
};

// One attempt to get the rest of the file.
Attempt FetchRest(const ReleaseInfo &release, FileDownload &download, std::string *error) {
	CURL *curl = curl_easy_init();
	if (!curl) {
		*error = "Could not initialize the update download.";
		return Attempt::FAILED;
	}
	char curlError[CURL_ERROR_SIZE]{};
	curl_easy_setopt(curl, CURLOPT_URL, release.assetUrl.c_str());
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, FileWrite);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &download);
	curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)release.assetSize);
	curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)download.written);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curlError);
	SetCommonCurlOptions(curl, download.cancel);
	const CURLcode result = curl_easy_perform(curl);
	long responseCode = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &responseCode);
	curl_easy_cleanup(curl);

	if (result == CURLE_OK && !download.writeFailed && download.written == release.assetSize)
		return Attempt::COMPLETE;
	*error = curlError[0] ? curlError : "The update download failed.";
	if (download.writeFailed || download.cancel->load(std::memory_order_relaxed))
		return Attempt::FAILED;
	if (result == CURLE_RANGE_ERROR || responseCode == 416) {
		// (the server only gives the whole file)
		download.Restart();
		return Attempt::INTERRUPTED;
	}
	const bool refused = result == CURLE_HTTP_RETURNED_ERROR && responseCode < 500 && responseCode != 408 && responseCode != 429;
	return refused || result == CURLE_PEER_FAILED_VERIFICATION ? Attempt::FAILED : Attempt::INTERRUPTED;
}

// False when it was cancelled.
bool WaitBeforeRetry(const std::atomic<bool> &cancel, int seconds) {
	for (int tenths = seconds * 10; tenths > 0; --tenths) {
		if (cancel.load(std::memory_order_relaxed))
			return false;
		sleep_ms(100, "update-retry");
	}
	return true;
}

bool HasDownloadSpace(const std::string &path, uint64_t size) {
	struct statvfs info{};
	if (statvfs(path.c_str(), &info) != 0)
		return true;
	unsigned __int128 available = (unsigned __int128)info.f_bavail * info.f_frsize;
	return available >= (unsigned __int128)size + 8 * 1024 * 1024;
}

bool DownloadRelease(const ReleaseInfo &release, const std::string &executablePath, std::atomic<bool> *cancel,
	std::atomic<uint64_t> *downloaded, std::string *error) {
	std::array<u8, SHA256_HASH_SIZE> expectedHash{};
	if (!ParseSHA256(release.assetDigest, &expectedHash)) {
		*error = "The GitHub release asset does not provide a valid SHA-256 digest.";
		return false;
	}
	if (!HasDownloadSpace(executablePath, release.assetSize)) {
		*error = "There is not enough free SD card space for this update.";
		return false;
	}
	std::string temporary = executablePath + ".update.tmp";
	std::remove(temporary.c_str());
	FILE *file = std::fopen(temporary.c_str(), "wb");
	if (!file) {
		*error = "Could not create the update file on the SD card.";
		return false;
	}
	// (curl hands over 16 KiB at a time)
	std::setvbuf(file, nullptr, _IOFBF, 1024 * 1024);
	FileDownload download{};
	download.file = file;
	download.maximum = release.assetSize;
	download.cancel = cancel;
	download.downloaded = downloaded;
	sha256ContextCreate(&download.hash);
	Attempt attempt = Attempt::INTERRUPTED;
	for (int inVain = 0; attempt == Attempt::INTERRUPTED;) {
		const uint64_t before = download.written;
		attempt = FetchRest(release, download, error);
		inVain = download.written > before ? 1 : inVain + 1;
		if (attempt == Attempt::INTERRUPTED && (inVain >= MAXIMUM_ATTEMPTS || !WaitBeforeRetry(*cancel, inVain)))
			break;
	}
	bool fileOK = !download.writeFailed;
	if (std::fflush(file) != 0 || fsync(fileno(file)) != 0)
		fileOK = false;
	if (std::fclose(file) != 0)
		fileOK = false;
	fsdevCommitDevice("sdmc");
	if (cancel->load(std::memory_order_relaxed)) {
		std::remove(temporary.c_str());
		*error = "Update download cancelled.";
		return false;
	}
	if (attempt != Attempt::COMPLETE || !fileOK) {
		std::remove(temporary.c_str());
		if (!fileOK)
			*error = "The update could not be written to the SD card.";
		return false;
	}
	std::array<u8, SHA256_HASH_SIZE> actualHash{};
	sha256ContextGetHash(&download.hash, actualHash.data());
	if (actualHash != expectedHash || !ValidNRO(temporary, release.assetSize)) {
		std::remove(temporary.c_str());
		*error = actualHash != expectedHash ? "The downloaded update failed SHA-256 verification." :
			"The downloaded update is not a valid NRO.";
		return false;
	}
	return true;
}

bool ReplaceExecutable(const std::string &executablePath, std::string *error) {
	std::string temporary = executablePath + ".update.tmp";
	std::string backup = executablePath + ".update.old";
	struct stat currentStat{};
	bool haveCurrent = lstat(executablePath.c_str(), &currentStat) == 0 && S_ISREG(currentStat.st_mode) && !S_ISLNK(currentStat.st_mode);
	if (!haveCurrent) {
		*error = "The installed PPSSPP NRO is missing or is not a regular file.";
		return false;
	}
	struct stat backupStat{};
	if (lstat(backup.c_str(), &backupStat) == 0 && std::remove(backup.c_str()) != 0) {
		*error = "Could not remove the previous update backup.";
		return false;
	}
	if (std::rename(executablePath.c_str(), backup.c_str()) != 0) {
		*error = StringFromFormat("Could not preserve the installed PPSSPP NRO: %s.", std::strerror(errno));
		return false;
	}
	if (std::rename(temporary.c_str(), executablePath.c_str()) != 0) {
		std::rename(backup.c_str(), executablePath.c_str());
		fsdevCommitDevice("sdmc");
		*error = "Could not activate the downloaded update.";
		return false;
	}
	fsdevCommitDevice("sdmc");
	if (!ValidNRO(executablePath, 0)) {
		std::remove(executablePath.c_str());
		std::rename(backup.c_str(), executablePath.c_str());
		fsdevCommitDevice("sdmc");
		*error = "The installed update failed final validation.";
		return false;
	}
	return true;
}

std::string NormalizeTag(std::string tag) {
	while (!tag.empty() && std::isspace((unsigned char)tag.front()))
		tag.erase(tag.begin());
	while (!tag.empty() && std::isspace((unsigned char)tag.back()))
		tag.pop_back();
	if (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V'))
		tag.erase(tag.begin());
	return tag;
}

bool ParseVersion(const std::string &tag, std::vector<uint64_t> *parts) {
	std::string normalized = NormalizeTag(tag);
	size_t position = 0;
	while (position < normalized.size()) {
		if (!std::isdigit((unsigned char)normalized[position]))
			break;
		uint64_t value = 0;
		while (position < normalized.size() && std::isdigit((unsigned char)normalized[position])) {
			unsigned digit = normalized[position++] - '0';
			if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10)
				return false;
			value = value * 10 + digit;
		}
		parts->push_back(value);
		if (position == normalized.size() || normalized[position] == '-' || normalized[position] == '+')
			break;
		if (normalized[position++] != '.')
			return false;
	}
	return !parts->empty();
}

bool IsNewer(const std::string &candidate, const std::string &installed) {
	std::string candidateTag = NormalizeTag(candidate);
	std::string installedTag = NormalizeTag(installed);
	if (candidateTag == installedTag)
		return false;
	std::vector<uint64_t> candidateParts;
	std::vector<uint64_t> installedParts;
	if (!ParseVersion(candidateTag, &candidateParts) || !ParseVersion(installedTag, &installedParts))
		return true;
	size_t count = std::max(candidateParts.size(), installedParts.size());
	for (size_t index = 0; index < count; ++index) {
		uint64_t candidatePart = index < candidateParts.size() ? candidateParts[index] : 0;
		uint64_t installedPart = index < installedParts.size() ? installedParts[index] : 0;
		if (candidatePart != installedPart)
			return candidatePart > installedPart;
	}
	return true;
}

}  // namespace

struct SwitchUpdateTask::Impl {
	std::mutex mutex;
	std::thread worker;
	UpdateState state = UpdateState::Checking;
	ReleaseInfo release;
	std::string error;
	std::atomic<bool> cancel{false};
	std::atomic<uint64_t> downloaded{0};
	std::atomic<uint64_t> total{0};

	~Impl() {
		CancelAndJoin();
	}

	void CancelAndJoin() {
		cancel.store(true, std::memory_order_relaxed);
		if (worker.joinable())
			worker.join();
	}

	UpdateSnapshot Snapshot() {
		UpdateSnapshot snapshot;
		{
			std::scoped_lock lock(mutex);
			snapshot.state = state;
			snapshot.release = release;
			snapshot.error = error;
		}
		snapshot.downloaded = downloaded.load(std::memory_order_relaxed);
		snapshot.total = total.load(std::memory_order_relaxed);
		return snapshot;
	}

	void StartCheck() {
		CancelAndJoin();
		cancel.store(false, std::memory_order_relaxed);
		downloaded.store(0, std::memory_order_relaxed);
		total.store(0, std::memory_order_relaxed);
		{
			std::scoped_lock lock(mutex);
			state = UpdateState::Checking;
			release = {};
			error.clear();
		}
		worker = std::thread([this] {
			SetCurrentThreadAffinity(ThreadAffinityRole::IO);
			SetCurrentThreadName("SwitchUpdateCheck");
			ReleaseInfo found;
			std::string failure;
			bool success = FetchLatestRelease(&cancel, &found, &failure);
			std::scoped_lock lock(mutex);
			if (!success) {
				error = std::move(failure);
				state = cancel.load(std::memory_order_relaxed) ? UpdateState::Cancelled : UpdateState::Error;
				return;
			}
			release = std::move(found);
			state = IsNewer(release.tag, PPSSPP_SWITCH_RELEASE_VERSION) ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
		});
	}

	void StartDownload() {
		ReleaseInfo selected;
		{
			std::scoped_lock lock(mutex);
			if (state != UpdateState::UpdateAvailable)
				return;
			selected = release;
		}
		CancelAndJoin();
		cancel.store(false, std::memory_order_relaxed);
		downloaded.store(0, std::memory_order_relaxed);
		total.store(selected.assetSize, std::memory_order_relaxed);
		{
			std::scoped_lock lock(mutex);
			state = UpdateState::Downloading;
			error.clear();
		}
		worker = std::thread([this, selected = std::move(selected)] {
			SetCurrentThreadAffinity(ThreadAffinityRole::IO);
			SetCurrentThreadName("SwitchUpdateDownload");
			std::string failure;
			bool success = DownloadRelease(selected, executablePath_, &cancel, &downloaded, &failure);
			std::scoped_lock lock(mutex);
			if (success) {
				state = UpdateState::ReadyToInstall;
			} else {
				error = std::move(failure);
				state = cancel.load(std::memory_order_relaxed) ? UpdateState::Cancelled : UpdateState::Error;
			}
		});
	}

	bool ScheduleInstall() {
		{
			std::scoped_lock lock(mutex);
			if (state != UpdateState::ReadyToInstall)
				return false;
			state = UpdateState::Installing;
		}
		if (worker.joinable())
			worker.join();
		// The mounted RomFS holds the executable open. The restart path releases
		// it after all asset readers have finished, then replaces the file.
		installPending_ = true;
		return true;
	}
};

SwitchUpdateTask::SwitchUpdateTask() : impl_(new Impl()) {}
SwitchUpdateTask::~SwitchUpdateTask() = default;
SwitchUpdateSnapshot SwitchUpdateTask::Snapshot() { return impl_->Snapshot(); }
SwitchUpdateState SwitchUpdateTask::State() {
	std::scoped_lock lock(impl_->mutex);
	return impl_->state;
}
void SwitchUpdateTask::StartCheck() { impl_->StartCheck(); }
void SwitchUpdateTask::StartDownload() { impl_->StartDownload(); }
void SwitchUpdateTask::Cancel() { impl_->cancel.store(true, std::memory_order_relaxed); }
bool SwitchUpdateTask::ScheduleInstall() { return impl_->ScheduleInstall(); }

bool SwitchUpdate_InstallPending(bool romfsUnmounted, std::string *error) {
	if (!installPending_) {
		return true;
	}
	installPending_ = false;
	if (!romfsUnmounted) {
		*error = "Could not close PPSSPP's RomFS before installing the update.";
		return false;
	}
	return ReplaceExecutable(executablePath_, error);
}

void SwitchUpdate_SetExecutablePath(std::string path) {
	executablePath_ = std::move(path);
}

bool SwitchUpdate_RecoverInstallation(std::string *error) {
	if (executablePath_.empty()) {
		*error = "The PPSSPP NRO path is unavailable.";
		return false;
	}
	std::string backup = executablePath_ + ".update.old";
	std::string temporary = executablePath_ + ".update.tmp";
	struct stat currentStat{};
	struct stat backupStat{};
	bool haveCurrent = lstat(executablePath_.c_str(), &currentStat) == 0;
	bool haveBackup = lstat(backup.c_str(), &backupStat) == 0;
	if (lstat(temporary.c_str(), &currentStat) == 0 && std::remove(temporary.c_str()) != 0) {
		*error = "Could not remove an incomplete update download.";
		return false;
	}
	if (!haveCurrent && haveBackup) {
		if (!ValidNRO(backup, 0) || std::rename(backup.c_str(), executablePath_.c_str()) != 0) {
			*error = "Could not restore PPSSPP after an interrupted update.";
			return false;
		}
		fsdevCommitDevice("sdmc");
		return true;
	}
	if (haveCurrent && haveBackup) {
		if (ValidNRO(executablePath_, 0)) {
			if (std::remove(backup.c_str()) != 0) {
				*error = "Could not remove the previous update backup.";
				return false;
			}
		} else {
			if (!ValidNRO(backup, 0) || std::remove(executablePath_.c_str()) != 0 ||
				std::rename(backup.c_str(), executablePath_.c_str()) != 0) {
				*error = "Could not roll back an invalid PPSSPP update.";
				return false;
			}
		}
		fsdevCommitDevice("sdmc");
	}
	return true;
}

#endif
