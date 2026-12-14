#pragma once
#include "vulkan.h"

#include <atomic>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

// Deadcast: the shader cache, Vulkan's pipeline cache (the GPU code the driver compiled for each pipeline), is the
// game's own, beside its save states (<disc>.shaders; deadcast/shaders.h). Read as the game starts; written as the menu
// opens, if pipelines were compiled since, on a thread of its own: to <file>.new, then renamed over the file, so a write
// cut short leaves the old file whole (the GPU driver crashes reading a damaged one); never written at exit. Emptied from
// Options. A game's cache takes the place of the empty one the device starts with, and an empty one takes its place when
// deleted, while the renderer runs: pipelines are made under the cache's lock (createGraphicsPipeline).
class ShaderCache
{
public:
	// an empty cache, for what is made before a game starts
	void init(vk::Device device);
	// a write under way finished first
	void term();
	// the game's file read into a cache that takes the place of the one in use
	void open(const std::string& file);
	void save();
	// the file deleted, the game going on with an empty cache; false with why
	bool remove(std::string& error);
	bool isOpen() const;
	vk::UniquePipeline createGraphicsPipeline(const vk::GraphicsPipelineCreateInfo& info);

private:
	void waitForWrite();

	vk::Device device;
	mutable std::shared_mutex mutex;	// over cache and path
	vk::UniquePipelineCache cache;
	std::string path;					// the game's file ("": no game's open)
	std::atomic<size_t> savedSize { 0 };	// the size of the cache's data as read or last written
	std::thread writer;
};
