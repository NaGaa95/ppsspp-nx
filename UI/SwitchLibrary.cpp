#include "UI/SwitchLibrary.h"
#include "Common/Log.h"
#include "Core/FileLoaders/PS1EbootFileLoader.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

#include <switch.h>

#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/StringUtils.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"

namespace SwitchLibrary {
namespace {

constexpr const char *kConfigPath = "/switch/ppsspp-nx/library.ini";
constexpr const char *kDefaultGamesPath = "/switch/ppsspp-nx/games";
constexpr std::string_view kForwarderTargetPrefix = "ppsspp-nx-forwarder:v1:";

std::mutex s_mutex;
std::condition_variable s_condition;
std::vector<Source> s_sources;
std::vector<SwitchStorage::SmbShare> s_smbShares;
std::vector<Path> s_games;
std::thread s_worker;
bool s_initialized = false;
bool s_scanAll = false;
bool s_scanNew = false;  // only the folders that are new, or on another drive or connection than before
std::atomic_bool s_stop{false};
std::atomic_bool s_scanning{false};
std::atomic_uint64_t s_generation{0};
std::atomic<double> s_connectingUntil{0.0};  // the shares with game folders, at the start

std::string Trim(std::string value) {
	while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ' || value.back() == '\t'))
		value.pop_back();
	size_t start = 0;
	while (start < value.size() && (value[start] == ' ' || value[start] == '\t'))
		++start;
	return value.substr(start);
}

std::map<std::string, std::string> ReadConfig() {
	std::map<std::string, std::string> values;
	FILE *file = std::fopen(kConfigPath, "rb");
	if (!file)
		file = std::fopen((std::string(kConfigPath) + SwitchStorage::kReplacedSuffix).c_str(), "rb");
	if (!file)
		return values;
	char line[4096];
	while (std::fgets(line, sizeof(line), file)) {
		std::string text = Trim(line);
		if (text.empty() || text[0] == '#' || text[0] == ';' || text[0] == '[')
			continue;
		size_t separator = text.find('=');
		if (separator != std::string::npos)
			values[Trim(text.substr(0, separator))] = Trim(text.substr(separator + 1));
	}
	std::fclose(file);
	return values;
}

std::string Value(const std::map<std::string, std::string> &values, const std::string &key) {
	auto it = values.find(key);
	return it == values.end() ? std::string() : it->second;
}

std::string CleanValue(std::string value) {
	value.erase(std::remove(value.begin(), value.end(), '\r'), value.end());
	value.erase(std::remove(value.begin(), value.end(), '\n'), value.end());
	return value;
}

std::vector<SwitchStorage::SmbShare> ParseSmbShares(const std::map<std::string, std::string> &values) {
	std::vector<SwitchStorage::SmbShare> shares;
	int count = std::clamp(std::atoi(Value(values, "SmbCount").c_str()), 0, 16);
	for (int i = 0; i < count; ++i) {
		std::string prefix = "Smb" + std::to_string(i);
		SwitchStorage::SmbShare share;
		share.id = Value(values, prefix + "Id");
		share.name = Value(values, prefix + "Name");
		share.server = Value(values, prefix + "Server");
		share.share = Value(values, prefix + "Share");
		share.path = Value(values, prefix + "Path");
		share.user = Value(values, prefix + "User");
		share.password = Value(values, prefix + "Password");
		share.domain = Value(values, prefix + "Domain");
		share.autoMount = Value(values, prefix + "AutoMount") != "0";
		if (!share.id.empty() && !share.server.empty() && !share.share.empty())
			shares.push_back(std::move(share));
	}
	return shares;
}

std::string HexEncode(std::string_view value) {
	static constexpr char digits[] = "0123456789abcdef";
	std::string result;
	result.reserve(value.size() * 2);
	for (unsigned char character : value) {
		result.push_back(digits[character >> 4]);
		result.push_back(digits[character & 0x0F]);
	}
	return result;
}

int HexValue(char character) {
	if (character >= '0' && character <= '9')
		return character - '0';
	if (character >= 'a' && character <= 'f')
		return character - 'a' + 10;
	if (character >= 'A' && character <= 'F')
		return character - 'A' + 10;
	return -1;
}

bool HexDecode(std::string_view encoded, std::string *value) {
	if ((encoded.size() & 1) != 0 || encoded.size() / 2 >= 2048)
		return false;
	value->clear();
	value->reserve(encoded.size() / 2);
	for (size_t i = 0; i < encoded.size(); i += 2) {
		const int high = HexValue(encoded[i]);
		const int low = HexValue(encoded[i + 1]);
		if (high < 0 || low < 0)
			return false;
		value->push_back(static_cast<char>((high << 4) | low));
	}
	return true;
}

bool ValidForwarderRelativePath(std::string_view path) {
	if (path.empty() || path.front() == '/' || path.find('\0') != std::string_view::npos ||
		path.find_first_of("\r\n") != std::string_view::npos)
		return false;
	for (size_t start = 0; start <= path.size();) {
		const size_t end = path.find('/', start);
		const std::string_view component = path.substr(start, end == std::string_view::npos ? path.size() - start : end - start);
		if (component.empty() || component == "." || component == "..")
			return false;
		if (end == std::string_view::npos)
			break;
		start = end + 1;
	}
	return true;
}

std::string MakeExternalForwarderTarget(std::string_view type, std::string_view id, std::string_view relative) {
	return std::string(kForwarderTargetPrefix) + std::string(type) + ":" + std::string(id) + ":" + HexEncode(relative);
}

void SaveConfigLocked() {
	File::CreateFullPath(Path("/switch/ppsspp-nx"));
	const Path temporary(std::string(kConfigPath) + ".tmp");
	FILE *file = File::OpenCFile(temporary, "wb");
	if (!file)
		return;
	std::fprintf(file, "[Library]\nSourceCount=%zu\n", s_sources.size());
	for (size_t i = 0; i < s_sources.size(); ++i) {
		const Source &source = s_sources[i];
		const char *type = source.type == SourceType::Usb ? "usb" : source.type == SourceType::Smb ? "smb" : "local";
		std::fprintf(file, "Source%zuType=%s\nSource%zuId=%s\nSource%zuPath=%s\n", i, type,
			i, CleanValue(source.id).c_str(), i, CleanValue(source.path).c_str());
	}
	std::fprintf(file, "\n[SMB]\nSmbCount=%zu\n", s_smbShares.size());
	for (size_t i = 0; i < s_smbShares.size(); ++i) {
		const auto &share = s_smbShares[i];
		std::fprintf(file,
			"Smb%zuId=%s\nSmb%zuName=%s\nSmb%zuServer=%s\nSmb%zuShare=%s\nSmb%zuPath=%s\n"
			"Smb%zuUser=%s\nSmb%zuPassword=%s\nSmb%zuDomain=%s\nSmb%zuAutoMount=%d\n",
			i, CleanValue(share.id).c_str(), i, CleanValue(share.name).c_str(), i, CleanValue(share.server).c_str(),
			i, CleanValue(share.share).c_str(), i, CleanValue(share.path).c_str(), i, CleanValue(share.user).c_str(),
			i, CleanValue(share.password).c_str(), i, CleanValue(share.domain).c_str(), i, share.autoMount ? 1 : 0);
	}
	const bool complete = !std::ferror(file);
	if (std::fclose(file) != 0 || !complete || !SwitchStorage::RenameOver(temporary, Path(kConfigPath))) {
		ERROR_LOG(Log::System, "Could not save %s", kConfigPath);
		File::Delete(temporary, true);
	}
}

std::string RelativeFromRoot(const std::string &path, const std::string &root) {
	std::string relative = path.substr(std::min(path.size(), root.size()));
	while (!relative.empty() && relative.front() == '/')
		relative.erase(relative.begin());
	return relative;
}

// Whether a path is the root, which a Path has without its last slash, or below it.
bool IsWithin(const std::string &path, std::string root) {
	while (!root.empty() && root.back() == '/')
		root.pop_back();
	return !root.empty() && path.compare(0, root.size(), root) == 0 && (path.size() == root.size() || path[root.size()] == '/');
}

Source MakeSource(const std::string &path, const std::vector<SwitchStorage::SmbShare> &shares) {
	for (const auto &location : SwitchStorage::ListUsbLocations()) {
		if (IsWithin(path, location.path))
			return {SourceType::Usb, location.id, RelativeFromRoot(path, location.path)};
	}
	for (const auto &share : shares) {
		const std::string folder = SwitchStorage::SmbBrowsePath(share), root = SwitchStorage::SmbRootPath(share.id);
		if (IsWithin(path, folder))
			return {SourceType::Smb, share.id, RelativeFromRoot(path, folder)};
		if (IsWithin(path, root))
			return {SourceType::Smb, share.id, "/" + RelativeFromRoot(path, root)};
	}
	return {SourceType::Local, {}, path};
}

std::string AppendRelative(std::string root, std::string relative) {
	if (relative.empty())
		return root;
	while (!relative.empty() && relative.front() == '/')
		relative.erase(relative.begin());
	if (!root.empty() && root.back() != '/')
		root.push_back('/');
	return root + relative;
}

std::string SourceKey(const Source &source) {
	return std::to_string((int)source.type) + "\n" + source.id + "\n" + source.path;
}

std::string ResolveSourceInternal(const Source &source, const std::vector<SwitchStorage::SmbShare> &shares) {
	if (source.type == SourceType::Local)
		return source.path;
	std::string root;
	if (source.type == SourceType::Usb) {
		root = SwitchStorage::ResolveUsbPath(source.id);
	} else {
		const auto it = std::find_if(shares.begin(), shares.end(), [&](const auto &share) { return share.id == source.id; });
		if (it != shares.end())
			root = !source.path.empty() && source.path.front() == '/' ? SwitchStorage::SmbRootPath(it->id) : SwitchStorage::SmbBrowsePath(*it);
	}
	return root.empty() ? std::string() : AppendRelative(root, source.path);
}

bool IsGameExtension(const Path &path) {
	const std::string extension = path.GetFileExtension();
	return extension == ".iso" || extension == ".cso" || extension == ".chd" || extension == ".pbp" ||
		extension == ".elf" || extension == ".prx" || extension == ".ppdmp" || extension == ".cue" ||
		extension == ".ccd" || extension == ".mds" || extension == ".bin" || extension == ".img";
}

// An extracted disc or an installed game: the folder itself is the game.
bool IsGameFolder(const Path &directory, const std::vector<File::FileInfo> &entries) {
	for (const File::FileInfo &entry : entries) {
		if (!entry.isDirectory && equalsNoCase(entry.name, "EBOOT.PBP") && File::Exists(directory / "EBOOT.PBP"))
			return true;
		if (entry.isDirectory && equalsNoCase(entry.name, "PSP_GAME") && File::Exists(directory / "PSP_GAME/SYSDIR"))
			return true;
	}
	return false;
}

void ScanDirectory(const Path &directory, std::vector<Path> &games, int depth = 0) {
	std::vector<File::FileInfo> entries;
	SwitchStorage::ListFolder(directory, &entries, &s_stop);
	if (depth && IsGameFolder(directory, entries)) {
		games.push_back(directory);
		return;
	}
	entries.erase(std::remove_if(entries.begin(), entries.end(), [](const auto &entry) { return entry.name[0] == '.'; }), entries.end());
	RemoveDescribedDiscImages(&entries);
	for (const File::FileInfo &entry : entries) {
		if (s_stop.load(std::memory_order_acquire))
			return;
		if (!entry.isDirectory) {
			if (IsGameExtension(entry.fullName))
				games.push_back(entry.fullName);
		} else if (depth < 24) {
			ScanDirectory(entry.fullName, games, depth + 1);
		}
	}
}

// What a folder is on at the moment. Empty: a drive that is not plugged in, or a share that was not connected yet.
std::string Connection(const Source &source) {
	if (source.type == SourceType::Usb)
		return SwitchStorage::ResolveUsbPath(source.id);
	if (source.type == SourceType::Local)
		return "SD";
	const uint64_t connection = SwitchStorage::SmbConnection(source.id);
	return connection ? std::to_string(connection) : std::string();
}

void Worker() {
	SetCurrentThreadName("SwitchLibrary");
	SetCurrentThreadAffinity(ThreadAffinityRole::IO);
	struct Found {
		std::string connection;
		std::vector<Path> games;
	};
	std::map<std::string, Found> found;
	for (;;) {
		std::vector<Source> sources;
		bool all;
		{
			std::unique_lock<std::mutex> lock(s_mutex);
			s_condition.wait(lock, [] { return s_scanAll || s_scanNew || s_stop.load(std::memory_order_acquire); });
			all = s_scanAll;
			s_scanAll = s_scanNew = false;
			sources = s_sources;
		}
		s_scanning.store(true, std::memory_order_release);
		std::map<std::string, Found> previous = std::move(found);
		found.clear();
		bool changed = false, connecting = false;
		for (const Source &source : sources) {
			const std::string key = SourceKey(source), connection = Connection(source);
			Found &folder = found[key] = std::move(previous[key]);
			connecting = connecting || (source.type == SourceType::Smb && connection.empty());
			// A share whose connection dropped keeps its games: it is connected again
			const bool readable = source.type != SourceType::Smb || SwitchStorage::IsSmbMounted(source.id);
			if (folder.connection == connection && !(all && readable))
				continue;
			changed = changed || folder.connection != connection;
			folder = {connection, {}};
			if (!connection.empty())
				ScanDirectory(Path(ResolveSource(source)), folder.games);
		}
		if (s_stop.load(std::memory_order_acquire))
			break;
		std::vector<Path> games;
		for (const auto &[key, folder] : found)
			games.insert(games.end(), folder.games.begin(), folder.games.end());
		std::sort(games.begin(), games.end(), [](const Path &a, const Path &b) { return a.ToString() < b.ToString(); });
		games.erase(std::unique(games.begin(), games.end()), games.end());
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			changed = changed || games != s_games;
			s_games = std::move(games);
		}
		if (!connecting)
			s_connectingUntil = 0.0;
		s_scanning.store(false, std::memory_order_release);
		if (changed)
			s_generation.fetch_add(1, std::memory_order_acq_rel);
	}
	s_scanning.store(false, std::memory_order_release);
}

void ScanNew() {
	std::lock_guard<std::mutex> lock(s_mutex);
	s_scanNew = true;
	s_condition.notify_one();
}

void StorageChanged(void *) {
	ScanNew();
}

}  // namespace

void Initialize() {
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		if (s_initialized)
			return;
		auto values = ReadConfig();
		int sourceCount = std::clamp(std::atoi(Value(values, "SourceCount").c_str()), 0, 64);
		for (int i = 0; i < sourceCount; ++i) {
			std::string prefix = "Source" + std::to_string(i);
			Source source;
			std::string type = Value(values, prefix + "Type");
			source.type = type == "usb" ? SourceType::Usb : type == "smb" ? SourceType::Smb : SourceType::Local;
			source.id = Value(values, prefix + "Id");
			source.path = Value(values, prefix + "Path");
			if (!source.path.empty() || source.type != SourceType::Local)
				s_sources.push_back(std::move(source));
		}
		s_smbShares = ParseSmbShares(values);
		// (a share's root and what is outside of its subfolder were saved as if on the SD card)
		for (Source &source : s_sources) {
			if (source.type == SourceType::Local)
				source = MakeSource(source.path, s_smbShares);
		}
		if (s_sources.empty()) {
			File::CreateFullPath(Path(kDefaultGamesPath));
			s_sources.push_back({SourceType::Local, {}, kDefaultGamesPath});
			SaveConfigLocked();
		}
		s_initialized = true;
	}
	SwitchStorage::InitializeUsb(nullptr);
}

void Start() {
	std::vector<SwitchStorage::SmbShare> shares;
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		if (!s_initialized || (s_worker.joinable() && !s_stop))
			return;
	}
	if (s_worker.joinable())
		s_worker.join();
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		s_stop = false;
		s_scanAll = true;
		shares = s_smbShares;
		for (const Source &source : s_sources) {
			if (std::any_of(shares.begin(), shares.end(), [&](const auto &share) { return share.autoMount && share.id == source.id; }))
				s_connectingUntil = time_now_d() + 8.0;
		}
	}
	s_scanning = true;
	SwitchStorage::SetUsbStatusCallback(StorageChanged, nullptr);
	s_worker = std::thread(Worker);
	for (const auto &share : shares) {
		if (share.autoMount)
			SwitchStorage::ConnectSmbInBackground(share);
	}
}

void Stop() {
	SwitchStorage::SetUsbStatusCallback(nullptr, nullptr);
	std::lock_guard<std::mutex> lock(s_mutex);
	s_stop = true;
	s_condition.notify_one();
}

void Shutdown() {
	Stop();
	if (s_worker.joinable())
		s_worker.join();
	SwitchStorage::Shutdown();
	std::lock_guard<std::mutex> lock(s_mutex);
	s_initialized = false;
}

std::vector<Source> GetSources() {
	std::lock_guard<std::mutex> lock(s_mutex);
	return s_sources;
}

std::string ResolveSource(const Source &source) {
	return ResolveSourceInternal(source, GetSmbShares());
}

std::string DescribeSource(const Source &source) {
	if (source.type == SourceType::Smb) {
		for (const auto &share : GetSmbShares()) {
			if (share.id == source.id)
				return AppendRelative(share.name + ":/", source.path);
		}
	}
	const std::string resolved = ResolveSource(source);
	return resolved.empty() ? "USB: " + source.path : resolved;
}

bool AddSource(const Path &path) {
	return ReplaceSource(SIZE_MAX, path);
}

bool ReplaceSource(size_t index, const Path &path) {
	Source source = MakeSource(path.ToString(), GetSmbShares());
	std::lock_guard<std::mutex> lock(s_mutex);
	auto same = [&](const Source &other) {
		return source.type == other.type && source.id == other.id && source.path == other.path;
	};
	if (std::any_of(s_sources.begin(), s_sources.end(), same))
		return false;
	if (index < s_sources.size())
		s_sources[index] = std::move(source);
	else
		s_sources.push_back(std::move(source));
	SaveConfigLocked();
	s_scanNew = true;
	s_condition.notify_one();
	return true;
}

void MoveSource(size_t index, int offset) {
	std::lock_guard<std::mutex> lock(s_mutex);
	const size_t target = index + offset;
	if (index >= s_sources.size() || target >= s_sources.size())
		return;
	std::swap(s_sources[index], s_sources[target]);
	SaveConfigLocked();
}

void RemoveSource(size_t index) {
	std::lock_guard<std::mutex> lock(s_mutex);
	if (index >= s_sources.size())
		return;
	s_sources.erase(s_sources.begin() + index);
	SaveConfigLocked();
	s_scanNew = true;
	s_condition.notify_one();
}

std::vector<SwitchStorage::SmbShare> GetSmbShares() {
	std::lock_guard<std::mutex> lock(s_mutex);
	return s_smbShares;
}

bool SaveSmbShare(const SwitchStorage::SmbShare &share, std::string *error) {
	bool validId = !share.id.empty() && share.id.size() <= 16 &&
		std::all_of(share.id.begin(), share.id.end(), [](unsigned char c) {
			return std::isalnum(c) || c == '_';
		});
	if (!validId || share.server.empty() || share.share.empty()) {
		if (error)
			*error = "Enter a server and a share name.";
		return false;
	}
	SwitchStorage::UnmountSmb(share.id);
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		auto it = std::find_if(s_smbShares.begin(), s_smbShares.end(), [&](const auto &item) { return item.id == share.id; });
		if (it == s_smbShares.end())
			s_smbShares.push_back(share);
		else
			*it = share;
		SaveConfigLocked();
	}
	if (share.autoMount)
		SwitchStorage::ConnectSmbInBackground(share);
	ScanNew();
	return true;
}

void RemoveSmbShare(const std::string &id) {
	SwitchStorage::UnmountSmb(id);
	std::lock_guard<std::mutex> lock(s_mutex);
	s_smbShares.erase(std::remove_if(s_smbShares.begin(), s_smbShares.end(), [&](const auto &share) {
		return share.id == id;
	}), s_smbShares.end());
	s_sources.erase(std::remove_if(s_sources.begin(), s_sources.end(), [&](const Source &source) {
		return source.type == SourceType::Smb && source.id == id;
	}), s_sources.end());
	SaveConfigLocked();
	s_scanNew = true;
	s_condition.notify_one();
}

void RequestScan() {
	std::lock_guard<std::mutex> lock(s_mutex);
	s_scanAll = true;
	s_condition.notify_one();
}

std::vector<Path> GetGames() {
	std::lock_guard<std::mutex> lock(s_mutex);
	return s_games;
}

uint64_t Generation() {
	return s_generation.load(std::memory_order_acquire);
}

bool IsScanning() {
	return s_scanning.load(std::memory_order_acquire) || time_now_d() < s_connectingUntil;
}

std::string MakeForwarderTarget(const Path &gamePath) {
	const std::string path = gamePath.ToString();
	for (const auto &location : SwitchStorage::ListUsbLocations()) {
		if (!IsWithin(path, location.path))
			continue;
		const std::string relative = RelativeFromRoot(path, location.path);
		if (ValidForwarderRelativePath(relative))
			return MakeExternalForwarderTarget("usb", location.id, relative);
	}

	for (const auto &share : GetSmbShares()) {
		const std::string root = SwitchStorage::SmbRootPath(share.id);
		if (!IsWithin(path, root))
			continue;
		const std::string relative = RelativeFromRoot(path, root);
		if (ValidForwarderRelativePath(relative))
			return MakeExternalForwarderTarget("smb", share.id, relative);
	}
	return path;
}

bool ResolveForwarderTarget(std::string_view target, std::string *gamePath, std::string *error) {
	if (!gamePath)
		return false;
	if (error)
		error->clear();
	auto fail = [&](const char *message) {
		gamePath->clear();
		if (error)
			*error = message;
		return false;
	};
	if (target.substr(0, kForwarderTargetPrefix.size()) != kForwarderTargetPrefix) {
		*gamePath = target;
		const Path path(*gamePath);
		return path.Type() != PathType::NATIVE || File::Exists(path) || fail("The game of this shortcut could not be found.");
	}
	const std::string_view encoded = target.substr(kForwarderTargetPrefix.size());
	const size_t typeEnd = encoded.find(':');
	const size_t idEnd = typeEnd == std::string_view::npos ? std::string_view::npos : encoded.find(':', typeEnd + 1);
	if (typeEnd == std::string_view::npos || idEnd == std::string_view::npos)
		return fail("The forwarder launch target is invalid.");

	const std::string_view type = encoded.substr(0, typeEnd);
	const std::string id(encoded.substr(typeEnd + 1, idEnd - typeEnd - 1));
	if (id.empty() || id.size() > 64 || id.find_first_of(":/\\\r\n") != std::string::npos)
		return fail("The forwarder launch target is invalid.");
	std::string relative;
	if (!HexDecode(encoded.substr(idEnd + 1), &relative) || !ValidForwarderRelativePath(relative))
		return fail("The forwarder launch target is invalid.");

	std::string root;
	if (type == "usb") {
		if (!SwitchStorage::InitializeUsb(error)) {
			gamePath->clear();
			return false;
		}
		for (int attempt = 0; attempt < 50 && root.empty(); ++attempt) {
			root = SwitchStorage::ResolveUsbPath(id);
			if (root.empty())
				sleep_ms(100, "forwarder-usb-mount");
		}
		if (root.empty())
			return fail("USB drive is not connected");
	} else if (type == "smb") {
		const auto shares = ParseSmbShares(ReadConfig());
		const auto share = std::find_if(shares.begin(), shares.end(), [&](const auto &item) { return item.id == id; });
		if (share == shares.end())
			return fail("Could not connect to the SMB share");
		if (!SwitchStorage::MountSmb(*share, error)) {
			gamePath->clear();
			return false;
		}
		root = SwitchStorage::SmbRootPath(id);
	} else {
		return fail("The forwarder launch target is invalid.");
	}

	*gamePath = AppendRelative(root, relative);
	if (gamePath->size() >= FS_MAX_PATH || !File::Exists(Path(*gamePath)))
		return fail("The game of this shortcut could not be found.");
	return true;
}

}  // namespace SwitchLibrary
