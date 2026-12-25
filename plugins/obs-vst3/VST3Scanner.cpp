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

#include "VST3Scanner.h"

#include <pluginterfaces/base/ipluginbase.h>
#include <public.sdk/source/vst/hosting/module.h>
#include <public.sdk/source/vst/moduleinfo/moduleinfo.h>
#include <public.sdk/source/vst/moduleinfo/moduleinfoparser.h>

#include <obs-data.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

bool hasVst3Extension(const std::filesystem::path &p)
{
	const std::string ext = p.extension().u8string();
	if (ext.size() != 5 || ext[0] != '.') {
		return false;
	}
#ifdef _WIN32
	return (ext[1] == 'v' || ext[1] == 'V') && (ext[2] == 's' || ext[2] == 'S') &&
	       (ext[3] == 't' || ext[3] == 'T') && ext[4] == '3';
#else
	return ext == ".vst3";
#endif
}

#ifdef _WIN32
bool statFileFingerprint(const std::filesystem::path &p, VST3FileFingerprint &out, bool *isDir = nullptr)
{
	WIN32_FILE_ATTRIBUTE_DATA fad{};
	if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
		return false;
	}

	const bool dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	if (isDir) {
		*isDir = dir;
	}

	ULARGE_INTEGER ft{};
	ft.LowPart = fad.ftLastWriteTime.dwLowDateTime;
	ft.HighPart = fad.ftLastWriteTime.dwHighDateTime;

	// Convert Windows FILETIME (100ns ticks since 1601-01-01) to Unix-epoch ns
	// without signed 64-bit overflow (valid for years ~1678..2261).
	constexpr uint64_t kWinToUnix100ns = 116444736000000000ULL;
	constexpr uint64_t kMaxDelta100ns = static_cast<uint64_t>(INT64_MAX / 100);
	if (ft.QuadPart >= kWinToUnix100ns) {
		const uint64_t delta = ft.QuadPart - kWinToUnix100ns;
		out.mtime_ns = delta <= kMaxDelta100ns ? static_cast<int64_t>(delta * 100ULL)
						       : static_cast<int64_t>(ft.QuadPart);
	} else {
		const uint64_t delta = kWinToUnix100ns - ft.QuadPart;
		out.mtime_ns = delta <= kMaxDelta100ns ? -static_cast<int64_t>(delta * 100ULL)
						       : static_cast<int64_t>(ft.QuadPart);
	}

	if (dir) {
		out.size = 0;
	} else {
		ULARGE_INTEGER sz{};
		sz.LowPart = fad.nFileSizeLow;
		sz.HighPart = fad.nFileSizeHigh;
		out.size = sz.QuadPart;
	}
	return true;
}
#else
bool statFileFingerprint(const std::filesystem::path &p, VST3FileFingerprint &out, bool *isDir = nullptr)
{
	namespace fs = std::filesystem;
	std::error_code ec;
	const auto st = fs::status(p, ec);
	if (ec || !fs::exists(st)) {
		return false;
	}

	const bool dir = fs::is_directory(st);
	if (isDir) {
		*isDir = dir;
	}

	const auto ftime = fs::last_write_time(p, ec);
	if (ec) {
		return false;
	}

	out.mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
	if (dir) {
		out.size = 0;
	} else {
		const auto sz = fs::file_size(p, ec);
		out.size = ec ? 0ULL : static_cast<uint64_t>(sz);
	}
	return true;
}
#endif

VST3FileFingerprint computeModuleFingerprint(const std::filesystem::path &modulePath, bool isDirectory)
{
	namespace fs = std::filesystem;
	VST3FileFingerprint fp{};

	if (!isDirectory) {
		statFileFingerprint(modulePath, fp);
		return fp;
	}

	VST3FileFingerprint binFp{};
	bool hasBin = false;

#ifdef _WIN32
	const fs::path binName = modulePath.filename();
#if defined(_M_ARM64)
	const char *const archDirs[] = {"arm64-win", "arm64ec-win", "x86_64-win"};
#elif defined(_M_X64) || defined(__x86_64__)
	const char *const archDirs[] = {"x86_64-win"};
#else
	const char *const archDirs[] = {"x86-win"};
#endif
	for (const char *archDir : archDirs) {
		const fs::path candidate = modulePath / "Contents" / archDir / binName;
		bool isDir = false;
		if (statFileFingerprint(candidate, binFp, &isDir) && !isDir) {
			hasBin = true;
			break;
		}
	}

	if (!hasBin) {
		for (const char *archDir : archDirs) {
			const fs::path binDir = modulePath / "Contents" / archDir;
			std::error_code ec;
			if (!fs::is_directory(binDir, ec) || ec) {
				continue;
			}
			for (const auto &entry : fs::directory_iterator(binDir, fs::directory_options::skip_permission_denied, ec)) {
				if (ec) {
					break;
				}
				std::error_code entryEc;
				if (entry.is_regular_file(entryEc) && !entryEc && hasVst3Extension(entry.path())) {
					if (statFileFingerprint(entry.path(), binFp)) {
						hasBin = true;
						break;
					}
				}
			}
			if (hasBin) {
				break;
			}
		}
	}
#elif defined(__APPLE__)
	{
		const fs::path candidate = modulePath / "Contents" / "MacOS" / modulePath.stem();
		bool isDir = false;
		if (statFileFingerprint(candidate, binFp, &isDir) && !isDir) {
			hasBin = true;
		}
	}
#elif defined(__linux__)
	{
		const std::string soName = modulePath.stem().u8string() + ".so";
#if defined(__aarch64__)
		const char *const archDir = "aarch64-linux";
#else
		const char *const archDir = "x86_64-linux";
#endif
		const fs::path candidate = modulePath / "Contents" / archDir / soName;
		bool isDir = false;
		if (statFileFingerprint(candidate, binFp, &isDir) && !isDir) {
			hasBin = true;
		}
	}
#endif

	VST3FileFingerprint infoFp{};
	bool infoIsDir = false;
	const fs::path infoPath = modulePath / "Contents" / "Resources" / "moduleinfo.json";
	const bool hasInfo = statFileFingerprint(infoPath, infoFp, &infoIsDir) && !infoIsDir;

	if (hasBin && hasInfo) {
		fp.mtime_ns = binFp.mtime_ns > infoFp.mtime_ns ? binFp.mtime_ns : infoFp.mtime_ns;
		fp.size = binFp.size + infoFp.size;
	} else if (hasBin) {
		fp = binFp;
	} else if (hasInfo) {
		fp = infoFp;
	} else {
		statFileFingerprint(modulePath, fp);
	}

	return fp;
}

} // namespace

std::vector<std::string> VST3Scanner::getDefaultSearchPaths()
{
	std::vector<std::string> paths;

#ifdef _WIN32
	char *programFiles = std::getenv("ProgramFiles");
	if (programFiles) {
		paths.emplace_back(std::string(programFiles) + "\\Common Files\\VST3");
	}

	const wchar_t *localAppData = _wgetenv(L"LOCALAPPDATA");
	if (localAppData) {
		char *utf8 = nullptr;
		if (os_wcs_to_utf8_ptr(localAppData, 0, &utf8)) {
			paths.emplace_back(std::string(utf8) + "\\Programs\\Common\\VST3");
		}
		bfree(utf8);
	}
#elif defined(__APPLE__)
	paths.emplace_back("/Library/Audio/Plug-Ins/VST3");
	if (const char *home = std::getenv("HOME")) {
		paths.emplace_back(std::string(home) + "/Library/Audio/Plug-Ins/VST3");
	}
#elif defined(__linux__)
	paths.emplace_back("/usr/lib/vst3");
	paths.emplace_back("/usr/local/lib/vst3");
	if (const char *home = std::getenv("HOME")) {
		paths.emplace_back(std::string(home) + "/.vst3");
	}
#endif
	return paths;
}

VST3DiscoveredMap VST3Scanner::discoverVST3Modules()
{
	namespace fs = std::filesystem;
	VST3DiscoveredMap discovered;

	for (const auto &folder : getDefaultSearchPaths()) {
		std::error_code ec;
		const fs::path root = fs::u8path(folder);
		if (!fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec) {
			continue;
		}

		fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
		fs::recursive_directory_iterator end;
		while (!ec && it != end) {
			const fs::directory_entry &entry = *it;
			const fs::path &p = entry.path();

			if (hasVst3Extension(p)) {
				std::error_code entryEc;
				if (entry.is_directory(entryEc) && !entryEc) {
					// Canonical bundle path: prune recursion so Contents/Resources is skipped.
					it.disable_recursion_pending();
					discovered.emplace(p.u8string(), computeModuleFingerprint(p, true));
				}
#ifdef _WIN32
				else if (entry.is_regular_file(entryEc) && !entryEc) {
					// Legacy flat .vst3 DLL file on Windows.
					discovered.emplace(p.u8string(), computeModuleFingerprint(p, false));
				}
#endif
			}

			it.increment(ec);
		}
	}

	return discovered;
}

static std::string lowerAscii(std::string s) noexcept
{
	for (auto &c : s) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return s;
}

void VST3Scanner::sort()
{
	std::sort(pluginList.begin(), pluginList.end(), [](const VST3ClassInfo &a, const VST3ClassInfo &b) {
		const auto an = lowerAscii(a.name);
		const auto bn = lowerAscii(b.name);
		if (an != bn) {
			return an < bn;
		}

		const auto ap = lowerAscii(a.pluginName);
		const auto bp = lowerAscii(b.pluginName);
		if (ap != bp) {
			return ap < bp;
		}

		if (a.path != b.path) {
			return a.path < b.path;
		}

		return a.id < b.id;
	});
}

bool VST3Scanner::hasVST3()
{
	namespace fs = std::filesystem;
	auto paths = getDefaultSearchPaths();

	for (const auto &folder : paths) {
		std::error_code ec;
		const fs::path root = fs::u8path(folder);
		if (!fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec) {
			continue;
		}

		fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
		fs::recursive_directory_iterator end;
		while (!ec && it != end) {
			const fs::directory_entry &entry = *it;
			const fs::path &p = entry.path();

			if (hasVst3Extension(p)) {
				std::error_code entryEc;
				if (entry.is_directory(entryEc) && !entryEc) {
					return true;
				}
#ifdef _WIN32
				if (entry.is_regular_file(entryEc) && !entryEc) {
					return true;
				}
#endif
			}

			it.increment(ec);
		}
	}

	return false;
}

static bool isInstrument(const std::vector<std::string> &subCategories)
{
	for (const auto &category : subCategories) {
		if (category.find("Instrument") != std::string::npos) {
			return true;
		}
	}

	return false;
}

bool VST3Scanner::scanForVST3Plugins(const VST3DiscoveredMap &discovered)
{
	pluginList.clear();
	classCount.clear();
	emptyModules.clear();

	for (const auto &[bundlePath, fp] : discovered) {
		if (!tryReadModuleInfo(bundlePath, fp)) {
			if (!addModuleClasses(bundlePath, fp)) {
				emptyModules.emplace(bundlePath, fp);
			}
		}
	}
	sort();
	return !pluginList.empty();
}

bool VST3Scanner::scanForVST3Plugins()
{
	return scanForVST3Plugins(discoverVST3Modules());
}

void VST3Scanner::updateModulesList(const std::unordered_map<std::string, ModuleCache> &cachedModules,
				    const VST3DiscoveredMap &cachedEmpty, const VST3DiscoveredMap &discovered)
{
	pluginList.clear();
	classCount.clear();
	emptyModules.clear();

	for (const auto &[path, fp] : discovered) {
		auto modIt = cachedModules.find(path);
		if (modIt != cachedModules.end()) {
			const ModuleCache &m = modIt->second;
			if (!m.discardable && m.hasFingerprint && m.fingerprint == fp) {
				for (const auto &classInfo : m.classes) {
					pluginList.push_back(classInfo);
					++classCount[path];
				}
				continue;
			}

			// kClassesDiscardable modules must always be reloaded from binary.
			if (m.discardable) {
				if (!addModuleClasses(path, fp)) {
					emptyModules.emplace(path, fp);
				}
				continue;
			}
		} else {
			auto emptyIt = cachedEmpty.find(path);
			if (emptyIt != cachedEmpty.end() && emptyIt->second == fp) {
				emptyModules.emplace(path, fp);
				continue;
			}
		}

		if (!tryReadModuleInfo(path, fp)) {
			if (!addModuleClasses(path, fp)) {
				emptyModules.emplace(path, fp);
			}
		}
	}

	sort();
}

bool VST3Scanner::loadCache(const std::string &jsonPath, std::unordered_map<std::string, ModuleCache> &modulesOut,
			    VST3DiscoveredMap &emptyOut, int64_t &versionOut)
{
	modulesOut.clear();
	emptyOut.clear();
	versionOut = 0;

	if (jsonPath.empty()) {
		return false;
	}

	obs_data_t *root = obs_data_create_from_json_file_safe(jsonPath.c_str(), "bak");
	if (!root) {
		return false;
	}

	versionOut = static_cast<int64_t>(obs_data_get_int(root, "version"));

	obs_data_array_t *jsonPluginList = obs_data_get_array(root, "plugins");
	if (!jsonPluginList) {
		obs_data_release(root);
		return false;
	}

	const size_t jsonPluginNumber = obs_data_array_count(jsonPluginList);
	for (size_t i = 0; i < jsonPluginNumber; ++i) {
		obs_data_t *obj = obs_data_array_item(jsonPluginList, i);
		VST3ClassInfo classInfo;

		classInfo.name = obs_data_get_string(obj, "name");
		classInfo.id = obs_data_get_string(obj, "id");
		classInfo.path = obs_data_get_string(obj, "path");
		classInfo.pluginName = obs_data_get_string(obj, "pluginName");
		classInfo.discardable = obs_data_get_bool(obj, "discardable");
		classInfo.isFX = obs_data_get_bool(obj, "isFX");

		const bool hasFp = versionOut >= kVst3CacheVersion && obs_data_has_user_value(obj, "mtime_ns") &&
				   obs_data_has_user_value(obj, "size");
		if (hasFp) {
			classInfo.mtime_ns = static_cast<int64_t>(obs_data_get_int(obj, "mtime_ns"));
			classInfo.size = static_cast<uint64_t>(obs_data_get_int(obj, "size"));
		}

		obs_data_release(obj);

		if (classInfo.path.empty()) {
			continue;
		}

		auto &m = modulesOut[classInfo.path];
		if (classInfo.discardable) {
			m.discardable = true;
		}
		if (hasFp) {
			if (m.classes.empty()) {
				m.hasFingerprint = true;
				m.fingerprint.mtime_ns = classInfo.mtime_ns;
				m.fingerprint.size = classInfo.size;
			} else if (!m.hasFingerprint || m.fingerprint.mtime_ns != classInfo.mtime_ns ||
				   m.fingerprint.size != classInfo.size) {
				m.hasFingerprint = false;
			}
		} else {
			m.hasFingerprint = false;
		}

		m.classes.push_back(std::move(classInfo));
	}
	obs_data_array_release(jsonPluginList);

	obs_data_array_t *jsonEmptyList = obs_data_get_array(root, "empty_modules");
	if (jsonEmptyList) {
		const size_t emptyCount = obs_data_array_count(jsonEmptyList);
		for (size_t i = 0; i < emptyCount; ++i) {
			obs_data_t *obj = obs_data_array_item(jsonEmptyList, i);
			std::string path = obs_data_get_string(obj, "path");
			const bool hasFp = versionOut >= kVst3CacheVersion &&
					   obs_data_has_user_value(obj, "mtime_ns") &&
					   obs_data_has_user_value(obj, "size");
			if (!path.empty() && hasFp) {
				VST3FileFingerprint fp{};
				fp.mtime_ns = static_cast<int64_t>(obs_data_get_int(obj, "mtime_ns"));
				fp.size = static_cast<uint64_t>(obs_data_get_int(obj, "size"));
				emptyOut.emplace(std::move(path), fp);
			}
			obs_data_release(obj);
		}
		obs_data_array_release(jsonEmptyList);
	}

	obs_data_release(root);
	return true;
}

bool VST3Scanner::saveCache(const std::string &jsonPath) const
{
	if (jsonPath.empty()) {
		return false;
	}

	obs_data_t *root = obs_data_create();
	obs_data_array_t *arr = obs_data_array_create();

	for (const auto &p : pluginList) {
		obs_data_t *obj = obs_data_create();
		obs_data_set_string(obj, "name", p.name.c_str());
		obs_data_set_string(obj, "id", p.id.c_str());
		obs_data_set_string(obj, "path", p.path.c_str());
		obs_data_set_string(obj, "pluginName", p.pluginName.c_str());
		obs_data_set_bool(obj, "discardable", p.discardable);
		obs_data_set_bool(obj, "isFX", p.isFX);
		obs_data_set_int(obj, "mtime_ns", static_cast<long long>(p.mtime_ns));
		obs_data_set_int(obj, "size", static_cast<long long>(p.size));
		obs_data_array_push_back(arr, obj);
		obs_data_release(obj);
	}

	obs_data_set_int(root, "version", static_cast<long long>(kVst3CacheVersion));
	obs_data_set_array(root, "plugins", arr);
	obs_data_array_release(arr);

	if (!emptyModules.empty()) {
		obs_data_array_t *emptyArr = obs_data_array_create();
		for (const auto &[path, fp] : emptyModules) {
			obs_data_t *obj = obs_data_create();
			obs_data_set_string(obj, "path", path.c_str());
			obs_data_set_int(obj, "mtime_ns", static_cast<long long>(fp.mtime_ns));
			obs_data_set_int(obj, "size", static_cast<long long>(fp.size));
			obs_data_array_push_back(emptyArr, obj);
			obs_data_release(obj);
		}
		obs_data_set_array(root, "empty_modules", emptyArr);
		obs_data_array_release(emptyArr);
	}

	const bool saved = obs_data_save_json_safe(root, jsonPath.c_str(), "tmp", "bak");
	obs_data_release(root);
	return saved;
}

bool VST3Scanner::tryReadModuleInfo(const std::string &bundlePath, const VST3FileFingerprint &fp)
{
	namespace fs = std::filesystem;

	std::error_code ec;
	const fs::path p = fs::u8path(bundlePath);
	if (!fs::is_directory(p, ec) || ec) {
		return false;
	}

	const fs::path jsonPath = p / "Contents" / "Resources" / "moduleinfo.json";
	if (!fs::exists(jsonPath, ec) || ec || !fs::is_regular_file(jsonPath, ec) || ec) {
		return false;
	}

	char *jsonBuf = os_quick_read_utf8_file(jsonPath.u8string().c_str());
	if (!jsonBuf) {
		return false;
	}

	std::string json(jsonBuf);
	bfree(jsonBuf);

	auto parsed = Steinberg::ModuleInfoLib::parseJson(json, nullptr);
	if (!parsed) {
		return false;
	}

	const bool discardable = (parsed.value().factoryInfo.flags & Steinberg::PFactoryInfo::kClassesDiscardable) != 0;
	if (discardable) {
		return addModuleClasses(bundlePath, fp);
	}

	return loadFromModuleInfo(*parsed, bundlePath, fp);
}

bool VST3Scanner::loadFromModuleInfo(const Steinberg::ModuleInfo &info, const std::string &bundlePath,
				     const VST3FileFingerprint &fp)
{
	const std::string pluginName = std::filesystem::u8path(bundlePath).stem().u8string();
	size_t added = 0;
	const bool discardable = (info.factoryInfo.flags & Steinberg::PFactoryInfo::kClassesDiscardable) != 0;
	for (const auto &c : info.classes) {
		if (c.category != kVstAudioEffectClass) {
			continue;
		}

		VST3ClassInfo entry;
		entry.id = c.cid;
		entry.name = c.name;
		entry.path = bundlePath;
		entry.pluginName = pluginName;
		entry.mtime_ns = fp.mtime_ns;
		entry.size = fp.size;
		entry.discardable = discardable;
		entry.isFX = !isInstrument(c.subCategories);

		pluginList.push_back(std::move(entry));
		++classCount[bundlePath];
		++added;
	}

	return added > 0;
}

bool VST3Scanner::addModuleClasses(const std::string &bundlePath, const VST3FileFingerprint &fp)
{
	std::string error;
	const std::filesystem::path fsPath = std::filesystem::u8path(bundlePath);
	const std::string pluginName = fsPath.stem().u8string();
	VST3FileFingerprint effectiveFp = fp;
	if (effectiveFp.mtime_ns == 0 && effectiveFp.size == 0) {
		std::error_code ec;
		const bool isDir = std::filesystem::is_directory(fsPath, ec) && !ec;
		effectiveFp = computeModuleFingerprint(fsPath, isDir);
	}

	size_t added = 0;
	VST3::Hosting::Module::Ptr module = VST3::Hosting::Module::create(bundlePath, error);

	if (!module) {
		// uncomment for debugging
		//blog(LOG_ERROR, "[VST3 Scanner] Module failed to load with error %s", error.c_str());
		return false;
	}

	VST3::Hosting::PluginFactory factory = module->getFactory();
	const bool discardable = factory.info().classesDiscardable();
	for (const auto &classInfo : factory.classInfos()) {
		if (classInfo.category() != kVstAudioEffectClass) {
			continue;
		}

		VST3ClassInfo entry;
		entry.id = classInfo.ID().toString();
		entry.name = classInfo.name();
		entry.pluginName = pluginName;
		entry.path = bundlePath;
		entry.mtime_ns = effectiveFp.mtime_ns;
		entry.size = effectiveFp.size;
		entry.discardable = discardable;
		entry.isFX = !isInstrument(classInfo.subCategories());

		pluginList.push_back(std::move(entry));
		++classCount[bundlePath];
		++added;
	}

	return added > 0;
}

bool VST3Scanner::moduleHasMultipleClasses(const std::string &bundlePath) const
{
	auto it = classCount.find(bundlePath);
	return it != classCount.end() && it->second > 1;
}

std::string VST3Scanner::getNameById(const std::string &class_id) const
{
	for (const auto &c : pluginList) {
		if (c.id == class_id) {
			return c.name;
		}
	}
	return {};
}

std::string VST3Scanner::getPathById(const std::string &class_id) const
{
	for (const auto &c : pluginList) {
		if (c.id == class_id) {
			return c.path;
		}
	}
	return {};
}
