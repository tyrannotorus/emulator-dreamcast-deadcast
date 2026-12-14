#include "shadercache.h"
#include "vulkan_context.h"
#include "deadcast/shaders.h"
#include "cfg/cfg.h"
#include "emulator.h"
#include "oslib/oslib.h"
#include "stdclass.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unistd.h>

namespace
{

// emu.cfg's [validate]: the file being read while the driver reads it. Still there at the next start: the driver crashed
// reading it, and it is deleted
constexpr const char *ValidateSection = "validate";
constexpr const char *ReadingKey = "shaderCacheReading";

std::string errorText(int error)
{
	return std::string(std::strerror(error)) + " (" + std::to_string(error) + ")";
}

// data to file.new, on the card, then renamed over file
bool writeFile(const std::string& file, const std::vector<u8>& data, std::string& error)
{
	const std::string temp = file + ".new";
	FILE *f = std::fopen(temp.c_str(), "wb");
	if (f == nullptr)
	{
		error = errorText(errno);
		return false;
	}
	bool written = std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fflush(f) == 0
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

std::vector<u8> readFile(const std::string& file)
{
	std::vector<u8> data;
	FILE *f = std::fopen(file.c_str(), "rb");
	if (f == nullptr)
		return data;
	std::fseek(f, 0, SEEK_END);
	const long size = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	if (size > 0)
	{
		data.resize(size);
		if (std::fread(data.data(), 1, data.size(), f) != data.size())
		{
			ERROR_LOG(RENDERER, "Deadcast: the shader cache %s cannot be read: %s", file.c_str(), errorText(errno).c_str());
			data.clear();
		}
	}
	std::fclose(f);
	return data;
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

void ShaderCache::init(vk::Device device)
{
	this->device = device;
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
		std::remove(crashed.c_str());
		removeEntry(ReadingKey);
		ERROR_LOG(RENDERER, "Deadcast: the GPU driver crashed reading the shader cache %s: deleted", crashed.c_str());
		os_notify("Shader cache damaged: deleted", 5000);
	}
	// a write cut short
	std::remove((file + ".new").c_str());
	std::vector<u8> data = readFile(file);
	vk::UniquePipelineCache read;
	if (data.empty())
		read = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo());
	else
	{
		config::saveStr(ValidateSection, ReadingKey, file);
		try {
			read = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo(vk::PipelineCacheCreateFlags(), data.size(), data.data()));
		} catch (const vk::SystemError& e) {
			std::remove(file.c_str());
			ERROR_LOG(RENDERER, "Deadcast: the shader cache %s cannot be read (%s): deleted", file.c_str(), e.what());
			os_notify("Shader cache damaged: deleted", 5000);
			data.clear();
			read = device.createPipelineCacheUnique(vk::PipelineCacheCreateInfo());
		}
		removeEntry(ReadingKey);
	}
	std::unique_lock<std::shared_mutex> lock(mutex);
	cache = std::move(read);
	path = file;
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
	if (data.size() == savedSize)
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

}
