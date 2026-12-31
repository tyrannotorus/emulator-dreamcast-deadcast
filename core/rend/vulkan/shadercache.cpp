// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadcast (built on Flycast): https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#include "shadercache.h"
#include "vulkan_context.h"
#include "deadcast/shaders.h"
#include "cfg/cfg.h"
#include "emulator.h"
#include "oslib/oslib.h"
#include "stdclass.h"

#include <xxhash.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unistd.h>

namespace
{

// emu.cfg's [validate]: the file whose data the driver is reading. Still there at the next start: the driver crashed on
// data that passed every check below (its own, from this build), and the file is deleted
constexpr const char *ValidateSection = "validate";
constexpr const char *ReadingKey = "shaderCacheReading";

// a .shaders file: this, then the driver's data, exactly as many bytes as it says, with that hash
struct FileHeader
{
	char magic[8];
	u64 size;
	u64 hash;	// XXH3_64bits of the data
};
constexpr char Magic[sizeof(FileHeader::magic)] = { 'D', 'C', 'S', 'H', 'A', 'D', 'R', '1' };

FileHeader headerOf(const std::vector<u8>& data)
{
	FileHeader header {};
	std::memcpy(header.magic, Magic, sizeof(Magic));
	header.size = data.size();
	header.hash = XXH3_64bits(data.data(), data.size());
	return header;
}

// why a file cannot go to the driver, nullptr if it can (its data then in data). Never given to the driver: damaged
// data (both drivers crash on it, with no error to return), nor data another device or driver build wrote
const char *check(const std::vector<u8>& file, const vk::PhysicalDeviceProperties& properties, std::vector<u8>& data)
{
	FileHeader header;
	if (file.size() < sizeof(header))
		return "damaged";
	std::memcpy(&header, file.data(), sizeof(header));
	const u8 *start = file.data() + sizeof(header);
	if (std::memcmp(header.magic, Magic, sizeof(Magic)) != 0 || header.size != file.size() - sizeof(header)
			|| XXH3_64bits(start, header.size) != header.hash)
		return "damaged";
	// Vulkan's header: its size, its version, then the device and the driver build that wrote the data
	u32 fields[4];
	if (header.size < sizeof(fields) + VK_UUID_SIZE)
		return "damaged";
	std::memcpy(fields, start, sizeof(fields));
	if (fields[0] < sizeof(fields) + VK_UUID_SIZE || fields[0] > header.size || fields[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE)
		return "damaged";
	if (fields[2] != properties.vendorID || fields[3] != properties.deviceID
			|| std::memcmp(start + sizeof(fields), properties.pipelineCacheUUID.data(), VK_UUID_SIZE) != 0)
		return "outdated";
	data.assign(start, start + header.size);
	return nullptr;
}

std::string errorText(int error)
{
	return std::string(std::strerror(error)) + " (" + std::to_string(error) + ")";
}

// the header and data to file.new, on the card, then renamed over file
bool writeFile(const std::string& file, const std::vector<u8>& data, std::string& error)
{
	const std::string temp = file + ".new";
	FILE *f = std::fopen(temp.c_str(), "wb");
	if (f == nullptr)
	{
		error = errorText(errno);
		return false;
	}
	const FileHeader header = headerOf(data);
	bool written = std::fwrite(&header, sizeof(header), 1, f) == 1
			&& std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fflush(f) == 0
			&& fsync(fileno(f)) == 0;
	int code = written ? 0 : errno;
	if (std::fclose(f) != 0 && written)
	{
		written = false;
		code = errno;
	}
	if (written && std::rename(temp.c_str(), file.c_str()) != 0)
	{
		written = false;
		code = errno;
	}
	if (!written)
	{
		error = errorText(code);
		std::remove(temp.c_str());
	}
	return written;
}

// false: the file is there but cannot be read (none: true, nothing in data)
bool readFile(const std::string& file, std::vector<u8>& data, std::string& error)
{
	data.clear();
	FILE *f = std::fopen(file.c_str(), "rb");
	if (f == nullptr)
	{
		if (errno == ENOENT)
			return true;
		error = errorText(errno);
		return false;
	}
	bool read = std::fseek(f, 0, SEEK_END) == 0;
	const long size = read ? std::ftell(f) : -1;
	read = size >= 0 && std::fseek(f, 0, SEEK_SET) == 0;
	if (read)
	{
		data.resize(size);
		read = std::fread(data.data(), 1, data.size(), f) == data.size();
	}
	if (!read)
	{
		error = std::ferror(f) || size < 0 ? errorText(errno) : "shorter than its size";
		data.clear();
	}
	std::fclose(f);
	return read;
}

// a file that cannot go to the driver, deleted: in the log, and on the screen
void discard(const std::string& file, const std::string& why, const char *shown)
{
	if (std::remove(file.c_str()) == 0 || errno == ENOENT)
		ERROR_LOG(RENDERER, "Deadcast: the shader cache %s %s: deleted", file.c_str(), why.c_str());
	else
		ERROR_LOG(RENDERER, "Deadcast: the shader cache %s %s, and cannot be deleted: %s", file.c_str(), why.c_str(),
				errorText(errno).c_str());
	os_notify((std::string("Shader cache ") + shown + ": deleted").c_str(), 5000);
}

void removeEntry(const char *key)
{
	if (config::hasEntry(ValidateSection, key))
		config::deleteEntry(ValidateSection, key);
}

// before each game's own: one file for every game, upstream's
void removeShared()
{
	const std::string shared = get_writable_data_path("vulkan_pipeline.cache");
	if (std::remove(shared.c_str()) == 0)
		NOTICE_LOG(RENDERER, "Deadcast: the shader cache all games shared (%s) deleted: each game has its own", shared.c_str());
	removeEntry("vkPipelineCache");
}

}	// namespace

void ShaderCache::init(vk::PhysicalDevice physicalDevice, vk::Device device)
{
	this->device = device;
	properties = physicalDevice.getProperties();
	std::unique_lock<std::shared_mutex> lock(mutex);
	cache = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo());
	path.clear();
}

void ShaderCache::term()
{
	waitForWrite();
	std::unique_lock<std::shared_mutex> lock(mutex);
	cache.reset();
	path.clear();
}

void ShaderCache::waitForWrite()
{
	if (writer.joinable())
		writer.join();
}

void ShaderCache::open(const std::string& file)
{
	waitForWrite();
	removeShared();
	// the driver crashed reading this one, the last time
	const std::string crashed = config::loadStr(ValidateSection, ReadingKey);
	if (!crashed.empty())
	{
		removeEntry(ReadingKey);
		discard(crashed, "crashed the GPU driver", "damaged");
	}
	// a write cut short
	std::remove((file + ".new").c_str());
	std::vector<u8> contents;
	std::vector<u8> data;
	std::string error;
	if (!readFile(file, contents, error))
		discard(file, "cannot be read (" + error + ")", "unreadable");
	else if (!contents.empty())
	{
		if (const char *why = check(contents, properties, data))
			discard(file, std::string("is ") + why, why);
	}
	vk::UniquePipelineCache read;
	if (data.empty())
		read = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo());
	else
	{
		config::saveStr(ValidateSection, ReadingKey, file);
		try {
			read = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo(vk::PipelineCacheCreateFlags(), data.size(), data.data()));
		} catch (const vk::SystemError& e) {
			discard(file, std::string("was refused by the GPU driver (") + e.what() + ")", "damaged");
			data.clear();
			read = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo());
		}
		removeEntry(ReadingKey);
	}
	std::unique_lock<std::shared_mutex> lock(mutex);
	cache = std::move(read);
	path = file;
	fileRead = !data.empty();
	savedSize = device.getPipelineCacheData(*cache).size();
	NOTICE_LOG(RENDERER, "Deadcast: shader cache %s, %zu bytes", file.c_str(), data.size());
}

void ShaderCache::save()
{
	std::vector<u8> data;
	std::string file;
	{
		std::shared_lock<std::shared_mutex> lock(mutex);
		if (path.empty())
			return;
		data = device.getPipelineCacheData(*cache);
		file = path;
	}
	// pipelines compiled since: the data's size (its bytes change as the driver uses its entries, a few in each)
	if (data.empty() || data.size() == savedSize)
		return;
	waitForWrite();
	savedSize = data.size();
	writer = std::thread([this, file, data = std::move(data)] {
		ThreadName _("deadcast-shaders");
		std::string error;
		if (writeFile(file, data, error))
			NOTICE_LOG(RENDERER, "Deadcast: shader cache %s written, %zu bytes", file.c_str(), data.size());
		else
		{
			// written again as the menu next opens
			savedSize = 0;
			ERROR_LOG(RENDERER, "Deadcast: the shader cache %s cannot be written: %s", file.c_str(), error.c_str());
		}
	});
}

bool ShaderCache::remove(std::string& error)
{
	waitForWrite();
	std::unique_lock<std::shared_mutex> lock(mutex);
	if (path.empty())
	{
		error = "no game's open";
		return false;
	}
	if (std::remove(path.c_str()) != 0 && errno != ENOENT)
	{
		error = errorText(errno);
		ERROR_LOG(RENDERER, "Deadcast: the shader cache %s cannot be deleted: %s", path.c_str(), error.c_str());
		return false;
	}
	cache = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo());
	savedSize = device.getPipelineCacheData(*cache).size();
	NOTICE_LOG(RENDERER, "Deadcast: shader cache %s deleted", path.c_str());
	return true;
}

bool ShaderCache::isOpen() const
{
	std::shared_lock<std::shared_mutex> lock(mutex);
	return !path.empty();
}

bool ShaderCache::noneSaved() const
{
	std::shared_lock<std::shared_mutex> lock(mutex);
	return !path.empty() && !fileRead;
}

vk::UniquePipeline ShaderCache::createGraphicsPipeline(const vk::GraphicsPipelineCreateInfo& info)
{
	std::shared_lock<std::shared_mutex> lock(mutex);
	return device.createGraphicsPipelineUnique(*cache, info).value;
}

namespace deadcast::shaders
{

namespace
{

// the emulator's context; none in a recomp module's host
VulkanContext *context()
{
	return GraphicsContext::Instance() != nullptr ? VulkanContext::Instance() : nullptr;
}

}

void open()
{
	if (VulkanContext *c = context(); c != nullptr && !settings.content.path.empty())
		c->GetShaderCache().open(hostfs::getGameDataPath(".shaders"));
}

void save()
{
	if (VulkanContext *c = context())
		c->GetShaderCache().save();
}

bool remove(std::string& error)
{
	VulkanContext *c = context();
	if (c == nullptr)
	{
		error = "the emulator is not running";
		return false;
	}
	return c->GetShaderCache().remove(error);
}

bool available()
{
	VulkanContext *c = context();
	return c != nullptr && c->GetShaderCache().isOpen();
}

bool noneSaved()
{
	VulkanContext *c = context();
	return c != nullptr && c->GetShaderCache().noneSaved();
}

}
