#include "Common/GPU/Deko3D/ShaderDiskCache.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Common/Crypto/sha1.h"
#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/Log.h"
#include "Common/StringUtils.h"
#include "Common/Thread/ThreadUtil.h"

namespace {

// In the file, followed by the binary.
struct Record {
	uint32_t magic, version, stage, arrays, textures, binarySize;
	uint8_t sourceHash[20], binaryHash[20];
};
constexpr uint32_t kMagic = 0x434B4544;
#if defined(__SWITCH2__)
constexpr uint32_t kVersion = 2;
#else
constexpr uint32_t kVersion = 3;
#endif
constexpr uint32_t kMinBinary = 24, kMaxBinary = 2 * 1024 * 1024;

bool Whole(const Record &record, size_t bytesAfter) {
	return record.magic == kMagic && record.version == kVersion && record.binarySize >= kMinBinary && record.binarySize <= kMaxBinary &&
		   record.binarySize <= bytesAfter;
}

void HashBinary(const Record &record, const char *binary, uint8_t hash[20]) {
	sha1_context digest;
	sha1_starts(&digest);
	sha1_update(&digest, (unsigned char *)&record, offsetof(Record, binaryHash));
	sha1_update(&digest, (unsigned char *)binary, (int)record.binarySize);
	sha1_finish(&digest, hash);
}

std::string Key(const uint8_t sourceHash[20]) {
	return std::string((const char *)sourceHash, 20);
}

}  // namespace

Deko3DShaderDiskCache::Deko3DShaderDiskCache(const Path &directory) : directory_(directory), pack_(directory / "shaders.pack") {
	ReadPack();
	moving_ = true;
	writer_ = std::thread([this] { WriteThread(); });
}

Deko3DShaderDiskCache::~Deko3DShaderDiskCache() {
	{
		std::lock_guard<std::mutex> guard(mutex_);
		quit_ = true;
	}
	wake_.notify_one();
	writer_.join();
}

void Deko3DShaderDiskCache::WriteThread() {
	SetCurrentThreadName("DekoShaderCache");
	SetCurrentThreadAffinity(ThreadAffinityRole::IO);
	MoveShaderFiles();
	std::unique_lock<std::mutex> guard(mutex_);
	while (true) {
		wake_.wait(guard, [this] { return quit_ || !unwritten_.empty(); });
		if (unwritten_.empty()) {
			return;
		}
		const std::string records = std::move(unwritten_);
		unwritten_.clear();
		guard.unlock();
		Append(records);
		guard.lock();
	}
}

void Deko3DShaderDiskCache::ReadPack() {
	std::string pack;
	if (!File::Exists(pack_) || !File::ReadBinaryFileToString(pack_, &pack)) {
		return;
	}
	size_t at = 0;
	while (pack.size() - at >= sizeof(Record)) {
		Record record;
		memcpy(&record, pack.data() + at, sizeof(record));
		const char *binary = pack.data() + at + sizeof(record);
		if (!Whole(record, pack.size() - at - sizeof(record))) {
			break;
		}
		// (a shader compiled again after its binary failed the hash comes later in the file, and replaces it)
		Entry &entry = shaders_[Key(record.sourceHash)];
		entry.stage = record.stage;
		entry.shader.arrays = record.arrays;
		entry.shader.textures = record.textures;
		entry.shader.binary.assign(binary, record.binarySize);
		memcpy(entry.binaryHash, record.binaryHash, 20);
		entry.checked = false;
		at += sizeof(record) + record.binarySize;
	}
	if (at == pack.size()) {
		return;
	}
	// A write that was cut short: nothing after it could be read, so the file ends at the last whole shader.
	WARN_LOG(Log::G3D, "deko3d shader cache: dropping %d bytes after the last whole shader", (int)(pack.size() - at));
	const Path temporary(pack_.ToString() + ".tmp");
	FILE *file = File::OpenCFile(temporary, "wb");
	if (!file) {
		return;
	}
	bool ok = fwrite(pack.data(), 1, at, file) == at;
	ok = fclose(file) == 0 && ok;
	if (ok && File::Delete(pack_)) {
		File::Rename(temporary, pack_);
	} else {
		File::Delete(temporary);
	}
}

bool Deko3DShaderDiskCache::Append(const std::string &records) {
	if (!File::CreateFullPath(directory_)) {
		return false;
	}
	FILE *file = File::OpenCFile(pack_, "ab");
	if (!file) {
		return false;
	}
	bool ok = fwrite(records.data(), 1, records.size(), file) == records.size();
	return fclose(file) == 0 && ok;
}

bool Deko3DShaderDiskCache::ReadShaderFile(const Path &path, std::string *record) const {
	if (!File::Exists(path) || !File::ReadBinaryFileToString(path, record) || record->size() < sizeof(Record)) {
		return false;
	}
	Record header;
	memcpy(&header, record->data(), sizeof(header));
	return Whole(header, record->size() - sizeof(header)) && header.binarySize == record->size() - sizeof(header);
}

void Deko3DShaderDiskCache::MoveShaderFiles() {
	std::vector<File::FileInfo> files;
	File::GetFilesInDir(directory_, &files, "dksh:tmp:");
	std::string records;
	std::vector<Path> read;
	for (const File::FileInfo &file : files) {
		if (quit_) {
			return;
		}
		if (file.isDirectory) {
			continue;
		}
		std::string bytes;
		if (ReadShaderFile(file.fullName, &bytes)) {
			Record record;
			memcpy(&record, bytes.data(), sizeof(record));
			std::lock_guard<std::mutex> guard(mutex_);
			auto [entry, added] = shaders_.try_emplace(Key(record.sourceHash));
			if (added) {
				entry->second.stage = record.stage;
				entry->second.shader.arrays = record.arrays;
				entry->second.shader.textures = record.textures;
				entry->second.shader.binary.assign(bytes.data() + sizeof(record), record.binarySize);
				memcpy(entry->second.binaryHash, record.binaryHash, 20);
				records += bytes;
			}
		}
		read.push_back(file.fullName);
	}
	// The files go only once what they held is in the one file.
	if (records.empty() || Append(records)) {
		for (const Path &path : read) {
			if (quit_) {
				return;
			}
			File::Delete(path);
		}
		if (!read.empty()) {
			INFO_LOG(Log::G3D, "deko3d shader cache: moved %d shader files into %s", (int)read.size(), pack_.c_str());
		}
	}
	moving_ = false;
}

bool Deko3DShaderDiskCache::Find(const uint8_t sourceHash[20], uint32_t stage, Shader *shader) {
	{
		std::lock_guard<std::mutex> guard(mutex_);
		auto entry = shaders_.find(Key(sourceHash));
		if (entry != shaders_.end()) {
			Entry &found = entry->second;
			if (!found.checked) {
				Record record{kMagic, kVersion, found.stage, found.shader.arrays, found.shader.textures, (uint32_t)found.shader.binary.size()};
				memcpy(record.sourceHash, sourceHash, 20);
				uint8_t hash[20];
				HashBinary(record, found.shader.binary.data(), hash);
				found.checked = memcmp(hash, found.binaryHash, 20) == 0;
			}
			if (found.checked && found.stage == stage) {
				*shader = found.shader;
				return true;
			}
			shaders_.erase(entry);
			return false;
		}
	}
	if (!moving_) {
		return false;
	}
	// Not moved yet, maybe.
	std::string name;
	for (int i = 0; i < 20; i++) {
		name += StringFromFormat("%02x", sourceHash[i]);
	}
	std::string bytes;
	if (!ReadShaderFile(directory_ / (name + ".dksh"), &bytes)) {
		return false;
	}
	Record record;
	memcpy(&record, bytes.data(), sizeof(record));
	uint8_t hash[20];
	HashBinary(record, bytes.data() + sizeof(record), hash);
	if (record.stage != stage || memcmp(record.sourceHash, sourceHash, 20) != 0 || memcmp(hash, record.binaryHash, 20) != 0) {
		return false;
	}
	shader->arrays = record.arrays;
	shader->textures = record.textures;
	shader->binary.assign(bytes.data() + sizeof(record), record.binarySize);
	return true;
}

void Deko3DShaderDiskCache::Add(const uint8_t sourceHash[20], uint32_t stage, const Shader &shader) {
	if (shader.binary.size() < kMinBinary || shader.binary.size() > kMaxBinary) {
		return;
	}
	Record record{kMagic, kVersion, stage, shader.arrays, shader.textures, (uint32_t)shader.binary.size()};
	memcpy(record.sourceHash, sourceHash, 20);
	HashBinary(record, shader.binary.data(), record.binaryHash);
	{
		std::lock_guard<std::mutex> guard(mutex_);
		Entry &entry = shaders_[Key(sourceHash)];
		entry.stage = stage;
		entry.shader = shader;
		memcpy(entry.binaryHash, record.binaryHash, 20);
		entry.checked = true;
		unwritten_.append((const char *)&record, sizeof(record));
		unwritten_ += shader.binary;
	}
	wake_.notify_one();
}
