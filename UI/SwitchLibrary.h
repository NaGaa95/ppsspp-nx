#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "Common/File/Path.h"
#include "Common/File/SwitchStorage.h"

namespace SwitchLibrary {

enum class SourceType {
	Local,
	Usb,
	Smb,
};

struct Source {
	SourceType type = SourceType::Local;
	std::string id;    // of the drive or the share
	std::string path;  // on it. On a share it starts in the share's subfolder, or in its root when it begins with a slash.
};

// Reads the folders and shares.
void Initialize();
// For the launcher: looks for games, and connects the shares that are to be connected at startup, both in the background.
void Start();
// For a game, so that nothing else reads from its drive. A scan ends soon after.
void Stop();
void Shutdown();

std::vector<Source> GetSources();
// Empty when its drive is not plugged in.
std::string ResolveSource(const Source &source);
std::string DescribeSource(const Source &source);
// False when the folder is in the library already.
bool AddSource(const Path &path);
bool ReplaceSource(size_t index, const Path &path);
void MoveSource(size_t index, int offset);
void RemoveSource(size_t index);

std::vector<SwitchStorage::SmbShare> GetSmbShares();
bool SaveSmbShare(const SwitchStorage::SmbShare &share, std::string *error = nullptr);
void RemoveSmbShare(const std::string &id);

void RequestScan();
std::vector<Path> GetGames();
uint64_t Generation();
bool IsScanning();

std::string MakeForwarderTarget(const Path &gamePath);
bool ResolveForwarderTarget(std::string_view target, std::string *gamePath, std::string *error = nullptr);

}  // namespace SwitchLibrary
