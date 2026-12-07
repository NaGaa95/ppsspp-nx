#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "Common/File/Path.h"

// Compiled deko3d shaders by the hash of their source, kept in one file that is read when the first shader is asked
// for. With a file per shader, each cost about 5 ms to open the first time a game used it, in every session.
class Deko3DShaderDiskCache {
public:
	struct Shader {
		uint32_t arrays = 0, textures = 0;
		std::string binary;
	};

	explicit Deko3DShaderDiskCache(const Path &directory);
	~Deko3DShaderDiskCache();

	bool Find(const uint8_t sourceHash[20], uint32_t stage, Shader *shader);
	void Add(const uint8_t sourceHash[20], uint32_t stage, const Shader &shader);

private:
	struct Entry {
		uint32_t stage = 0;
		Shader shader;
		uint8_t binaryHash[20]{};
		// Hashed against binaryHash when first used, not when the file is read.
		bool checked = false;
	};

	void ReadPack();
	bool Append(const std::string &records);
	// Shaders an earlier version kept as a file each: into the one file, on a thread, then deleted.
	void MoveShaderFiles();
	bool ReadShaderFile(const Path &path, std::string *record) const;

	const Path directory_, pack_;
	std::mutex mutex_, fileMutex_;
	std::unordered_map<std::string, Entry> shaders_;
	std::thread mover_;
	std::atomic<bool> moving_{false}, quit_{false};
};
