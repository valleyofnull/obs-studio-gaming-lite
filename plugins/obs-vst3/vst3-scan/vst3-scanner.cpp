/******************************************************************************
    Copyright (C) 2026 pkv <pkv@obsproject.com>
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

#include <VST3Scanner.h>

#include <obs-module.h>
#include <util/platform.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

VST3Scanner *list;
std::string vst3ConfigPath = "";

static bool scanVst3List(const VST3DiscoveredMap &discovered, bool forceRescan)
{
	try {
		using clock = std::chrono::steady_clock;
		auto start = clock::now();

		bool usedIncrementalCache = false;
		if (!forceRescan) {
			std::unordered_map<std::string, ModuleCache> cachedModules;
			VST3DiscoveredMap cachedEmpty;
			int64_t cacheVersion = 0;
			if (VST3Scanner::loadCache(vst3ConfigPath, cachedModules, cachedEmpty, cacheVersion) &&
			    cacheVersion >= kVst3CacheVersion) {
				list->updateModulesList(cachedModules, cachedEmpty, discovered);
				usedIncrementalCache = true;
			}
		}

		if (!usedIncrementalCache) {
			if (!list->scanForVST3Plugins(discovered)) {
				blog(LOG_INFO, "[VST3 Scanner] Full scan completed with 0 audio effect plugins.\n");
			}
		}

		size_t effectCount = 0;
		for (const auto &plugin : list->pluginList) {
			if (!plugin.isFX) {
				continue;
			}
			++effectCount;
		}
		auto end = clock::now();
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

		fprintf(stderr, "[VST3 Scanner] %s in %lld ms, found %zu plugins\n",
			usedIncrementalCache ? "Updated cache & non-cacheable VST3s" : "Completed full scan",
			static_cast<long long>(ms), effectCount);
		fflush(stderr);
		return list->saveCache(vst3ConfigPath);
	} catch (const std::exception &e) {
		blog(LOG_ERROR, "[VST3 Scanner] Scan aborted by an exception: %s\n", e.what());
		return false;
	} catch (...) {
		blog(LOG_ERROR, "[VST3 Scanner] Scan aborted by an unknown exception\n");
		return false;
	}
}

bool retrieveVst3List(bool forceRescan)
{
	list = new VST3Scanner();
	const VST3DiscoveredMap discovered = list->discoverVST3Modules();
	if (discovered.empty()) {
		list->saveCache(vst3ConfigPath);
		blog(LOG_INFO, "[VST3 Scanner] No VST3 were found\n");
		fprintf(stdout, "NO_VST3\n");
		fflush(stdout);
		return false;
	}

	return scanVst3List(discovered, forceRescan);
}

#ifdef _WIN32
int wmain(int argc, wchar_t *argv_w[])
#else
int main(int argc, char *argv[])
#endif
{
#ifdef _WIN32
	char **argv;

	SetErrorMode(SEM_FAILCRITICALERRORS);
	SetSearchPathMode(BASE_SEARCH_PATH_ENABLE_SAFE_SEARCHMODE | BASE_SEARCH_PATH_PERMANENT);
	SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	SetDllDirectoryW(L"");

	argv = static_cast<char **>(malloc(argc * sizeof(char *)));
	for (int i = 0; i < argc; i++) {
		size_t len = wcslen(argv_w[i]);
		int size;

		size = WideCharToMultiByte(CP_UTF8, 0, argv_w[i], (int)len, NULL, 0, NULL, NULL);
		argv[i] = static_cast<char *>(malloc(size + 1));
		WideCharToMultiByte(CP_UTF8, 0, argv_w[i], (int)len, argv[i], size + 1, NULL, NULL);
		argv[i][size] = 0;
	}

	auto freeArgv = [&]() {
		for (int i = 0; i < argc; i++) {
			free(argv[i]);
		}
		free(argv);
	};
#endif
	setvbuf(stderr, NULL, _IONBF, 0);

	if (argc < 2 || !argv[1]) {
		fprintf(stderr, "Usage: %s <vst3list.json> [--force]\n", argv[0]);
#ifdef _WIN32
		freeArgv();
#endif
		return EXIT_FAILURE;
	}
	vst3ConfigPath = argv[1];

	bool forceRescan = false;
	for (int i = 2; i < argc; ++i) {
		if (argv[i] && strcmp(argv[i], "--force") == 0) {
			forceRescan = true;
		}
	}

#ifdef _WIN32
	const auto separator = vst3ConfigPath.find_last_of("/\\");
#else
	const auto separator = vst3ConfigPath.find_last_of('/');
#endif
	if (separator != std::string::npos) {
		const auto directory = vst3ConfigPath.substr(0, separator + 1);

		if (os_mkdirs(directory.c_str()) == MKDIR_ERROR) {
			fprintf(stderr, "Cannot create cache directory: %s\n", directory.c_str());
#ifdef _WIN32
			freeArgv();
#endif
			return EXIT_FAILURE;
		}
	}

	if (!retrieveVst3List(forceRescan)) {
		fprintf(stderr, "Scan failed\n");
		delete list;
#ifdef _WIN32
		freeArgv();
#endif
		return EXIT_FAILURE;
	}

#ifdef _WIN32
	freeArgv();
#endif
	fprintf(stdout, "VST3_SCAN_DONE\n");
	std::fflush(stdout);
	delete list;
	return EXIT_SUCCESS;
}
