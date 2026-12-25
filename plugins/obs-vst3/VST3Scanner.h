/******************************************************************************
    Copyright (C) 2025-2026 pkv <pkv@obsproject.com>
    This file is part of obs-vst3.
    It uses the Steinberg VST3 SDK, which is licensed under MIT license.
    See https://github.com/steinbergmedia/vst3sdk for details.
    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.
    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.
    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#pragma once

#include <public.sdk/source/vst/moduleinfo/moduleinfo.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef kVstAudioEffectClass
#define kVstAudioEffectClass "Audio Module Class"
#endif

constexpr int64_t kVst3CacheVersion = 2;

struct VST3FileFingerprint {
	int64_t mtime_ns = 0;
	uint64_t size = 0;

	bool operator==(const VST3FileFingerprint &other) const noexcept
	{
		return mtime_ns == other.mtime_ns && size == other.size;
	}

	bool operator!=(const VST3FileFingerprint &other) const noexcept { return !(*this == other); }
};

struct VST3ClassInfo {
	std::string name;
	std::string id;
	std::string path;
	std::string pluginName;
	int64_t mtime_ns = 0;
	uint64_t size = 0;
	bool isFX = false;
	bool discardable =
		false; // Optional but requested to us by Steinberg: the classes need to be reloaded from the module at each host startup and can not be cached (ex: Waves plugins).
};

struct ModuleCache {
	bool discardable = false;
	bool hasFingerprint = false;
	VST3FileFingerprint fingerprint;
	std::vector<VST3ClassInfo> classes;
};

using VST3DiscoveredMap = std::unordered_map<std::string, VST3FileFingerprint>;

class VST3Scanner {
public:
	std::vector<std::string> getDefaultSearchPaths();
	std::string getNameById(const std::string &class_id) const;
	std::string getPathById(const std::string &class_id) const;
	bool moduleHasMultipleClasses(const std::string &bundlePath) const;
	bool hasVST3();
	VST3DiscoveredMap discoverVST3Modules();
	bool addModuleClasses(const std::string &bundlePath, const VST3FileFingerprint &fp = {});
	bool scanForVST3Plugins();
	bool scanForVST3Plugins(const VST3DiscoveredMap &discovered);
	std::vector<VST3ClassInfo> pluginList;
	void sort();
	std::unordered_map<std::string, size_t> classCount;
	VST3DiscoveredMap emptyModules;
	void updateModulesList(const std::unordered_map<std::string, ModuleCache> &cachedModules,
			       const VST3DiscoveredMap &cachedEmpty, const VST3DiscoveredMap &discovered);

	static bool loadCache(const std::string &jsonPath, std::unordered_map<std::string, ModuleCache> &modulesOut,
			      VST3DiscoveredMap &emptyOut, int64_t &versionOut);
	bool saveCache(const std::string &jsonPath) const;

private:
	bool tryReadModuleInfo(const std::string &bundlePath, const VST3FileFingerprint &fp);
	bool loadFromModuleInfo(const Steinberg::ModuleInfo &info, const std::string &bundlePath,
				const VST3FileFingerprint &fp);
};
