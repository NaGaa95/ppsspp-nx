#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "Common/File/DirListing.h"

namespace SwitchStorage
{
struct SmbShare
{
	std::string id;
	std::string name;
	std::string server;
	std::string share;
	std::string path;
	std::string user;
	std::string password;
	std::string domain;
	bool autoMount = true;
};

// A USB drive
struct Location
{
	std::string id;    // of the volume, always the same
	std::string path;  // the root, with a slash at the end; can be another drive's the next time
	std::string label;
};

// What is in a folder, in one pass and without the times: a stat() per file costs five requests on the SD card.
// False when it can't be read to its end.
bool ListFolder(const Path& path, std::vector<File::FileInfo>* entries, const std::atomic_bool* cancel = nullptr);
// Deletes a file, or a folder with everything in it. True when nothing is left.
bool RemoveTree(const Path& path, const std::atomic_bool* cancel = nullptr);
// rename(), which does not replace a file on Horizon. The replaced one, meanwhile under this suffix, comes back when it fails.
constexpr const char* kReplacedSuffix = ".nx-old";
bool RenameOver(const Path& source, const Path& destination);

using UsbStatusCallback = void (*)(void* userData);

bool InitializeUsb(std::string* error = nullptr);
void SetUsbStatusCallback(UsbStatusCallback callback, void* userData = nullptr);
std::string ResolveUsbPath(const std::string& id);
// A drive of the Switch 2 can't be ejected: it can be unplugged as soon as nothing is written to it.
#ifdef __SWITCH2__
inline constexpr bool CanEjectUsb = false;
#else
inline constexpr bool CanEjectUsb = true;
#endif
bool SafelyEjectUsb(const std::string& id, std::string* error = nullptr);
// Connects a share as ppssmb_<id>:/. A connection that drops is made again in the background, and open files go on being read.
bool MountSmb(const SmbShare& share, std::string* error = nullptr,
              const std::atomic_bool* cancel = nullptr);
// The same without waiting: tried again and again while the server can't be reached.
void ConnectSmbInBackground(const SmbShare& share);
void UnmountSmb(const std::string& id);
bool IsSmbMounted(const std::string& id);
// The number of the connection a share has, or had before it dropped. 0: none yet.
uint64_t SmbConnection(const std::string& id);

std::string SmbRootPath(const std::string& id);
std::string SmbBrowsePath(const SmbShare& share);
std::vector<Location> ListUsbLocations();
void Shutdown();
} // namespace SwitchStorage
