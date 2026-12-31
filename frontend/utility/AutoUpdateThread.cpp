#include "AutoUpdateThread.hpp"

#include <OBSApp.hpp>
#include <widgets/OBSBasic.hpp>

#include <qt-wrappers.hpp>

#include <curl/curl.h>
#include <mbedtls/md.h>
#include <nlohmann/json.hpp>

#include <QApplication>
#include <QMessageBox>
#include <QPushButton>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "moc_AutoUpdateThread.cpp"

/* ------------------------------------------------------------------------ */

#ifndef OBS_LITE_RELEASE_TAG
#define OBS_LITE_RELEASE_TAG "v33.1.0-lite"
#endif

#ifndef OBS_LITE_GITHUB_API_URL
#define OBS_LITE_GITHUB_API_URL "https://api.github.com/repos/valleyofnull/obs-studio-gaming-lite/releases/latest"
#endif

#ifdef __AVX2__
static constexpr const char *kObsLiteEdition = "AVX2";
#else
static constexpr const char *kObsLiteEdition = "Universal-SSE2";
#endif

namespace {

struct ObsLiteVersion {
	int major = 0;
	int minor = 0;
	int patch = 0;
	int rev = 0;

	bool valid() const { return major > 0 || minor > 0 || patch > 0; }

	bool operator>(const ObsLiteVersion &o) const
	{
		if (major != o.major)
			return major > o.major;
		if (minor != o.minor)
			return minor > o.minor;
		if (patch != o.patch)
			return patch > o.patch;
		return rev > o.rev;
	}
};

static ObsLiteVersion ParseObsLiteVersion(const std::string &tag)
{
	ObsLiteVersion v;
	size_t i = 0;
	while (i < tag.size() && !std::isdigit(static_cast<unsigned char>(tag[i])))
		i++;

	auto readInt = [&]() -> int {
		if (i >= tag.size() || !std::isdigit(static_cast<unsigned char>(tag[i])))
			return -1;
		int val = 0;
		while (i < tag.size() && std::isdigit(static_cast<unsigned char>(tag[i]))) {
			val = val * 10 + (tag[i] - '0');
			i++;
		}
		return val;
	};

	int n = readInt();
	if (n < 0)
		return v;
	v.major = n;
	if (i < tag.size() && tag[i] == '.') {
		i++;
		n = readInt();
		if (n >= 0)
			v.minor = n;
	}
	if (i < tag.size() && tag[i] == '.') {
		i++;
		n = readInt();
		if (n >= 0)
			v.patch = n;
	}

	/* Optional trailing revision number, e.g. v33.1.0-lite.2, v33.1.0-lite2, v33.1.0-r2 */
	while (i < tag.size() && !std::isdigit(static_cast<unsigned char>(tag[i])))
		i++;
	if (i < tag.size()) {
		n = readInt();
		if (n >= 0)
			v.rev = n;
	}
	return v;
}

static bool IsFrenchLocale()
{
	const char *loc = obs_get_locale();
	return loc && (strncmp(loc, "fr", 2) == 0 || strncmp(loc, "FR", 2) == 0);
}

static QString TrText(const char *en, const char *fr)
{
	return QString::fromUtf8(IsFrenchLocale() ? fr : en);
}

static std::string ToLowerAscii(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(),
		       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

static bool EndsWithCaseInsensitive(const std::string &str, const std::string &suffix)
{
	if (str.size() < suffix.size())
		return false;
	return ToLowerAscii(str.substr(str.size() - suffix.size())) == ToLowerAscii(suffix);
}

static bool ContainsCaseInsensitive(const std::string &str, const std::string &needle)
{
	return ToLowerAscii(str).find(ToLowerAscii(needle)) != std::string::npos;
}

static std::string ExtractSha256FromBody(const std::string &body, const std::string &assetName)
{
	if (body.empty() || assetName.empty())
		return {};

	std::istringstream iss(body);
	std::string line;
	std::string lowerAsset = ToLowerAscii(assetName);
	int checkNextLine = 0;

	auto findHex64 = [](const std::string &s) -> std::string {
		size_t run = 0;
		size_t start = 0;
		for (size_t i = 0; i <= s.size(); i++) {
			bool isHex = (i < s.size()) && std::isxdigit(static_cast<unsigned char>(s[i]));
			if (isHex) {
				if (run == 0)
					start = i;
				run++;
			} else {
				if (run == 64)
					return ToLowerAscii(s.substr(start, 64));
				run = 0;
			}
		}
		return {};
	};

	while (std::getline(iss, line)) {
		bool matchedLine = ContainsCaseInsensitive(line, lowerAsset);
		if (matchedLine || checkNextLine > 0) {
			std::string h = findHex64(line);
			if (!h.empty())
				return h;
			checkNextLine = matchedLine ? 1 : (checkNextLine - 1);
		}
	}
	return {};
}

static std::string ComputeFileSha256(const std::wstring &path)
{
	FILE *fp = _wfopen(path.c_str(), L"rb");
	if (!fp)
		return {};

	const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
	if (!info) {
		fclose(fp);
		return {};
	}

	mbedtls_md_context_t ctx;
	mbedtls_md_init(&ctx);
	if (mbedtls_md_setup(&ctx, info, 0) != 0 || mbedtls_md_starts(&ctx) != 0) {
		mbedtls_md_free(&ctx);
		fclose(fp);
		return {};
	}

	std::vector<unsigned char> buf(65536);
	size_t n = 0;
	while ((n = fread(buf.data(), 1, buf.size(), fp)) > 0) {
		mbedtls_md_update(&ctx, buf.data(), n);
	}
	fclose(fp);

	unsigned char digest[32] = {};
	int rc = mbedtls_md_finish(&ctx, digest);
	mbedtls_md_free(&ctx);
	if (rc != 0)
		return {};

	static constexpr char kHex[] = "0123456789abcdef";
	std::string out;
	out.reserve(64);
	for (unsigned char b : digest) {
		out.push_back(kHex[(b >> 4) & 0xF]);
		out.push_back(kHex[b & 0xF]);
	}
	return out;
}

static bool VerifyFileMagic(const std::wstring &path, bool expectExe)
{
	FILE *fp = _wfopen(path.c_str(), L"rb");
	if (!fp)
		return false;
	unsigned char hdr[4] = {};
	size_t n = fread(hdr, 1, sizeof(hdr), fp);
	fclose(fp);
	if (n < 4)
		return false;
	if (expectExe)
		return hdr[0] == 'M' && hdr[1] == 'Z';
	return hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 0x03 && hdr[3] == 0x04;
}

static size_t CurlWriteString(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	size_t total = size * nmemb;
	auto *out = static_cast<std::string *>(userdata);
	if (out->size() + total > 4 * 1024 * 1024)
		return 0;
	out->append(static_cast<const char *>(ptr), total);
	return total;
}

struct DownloadContext {
	FILE *fp = nullptr;
	AutoUpdateThread *thread = nullptr;
	std::function<void(curl_off_t, curl_off_t)> onProgress;
	uint64_t lastUiUpdateNs = 0;
	int lastPercent = -1;
};

static size_t CurlWriteFile(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	auto *ctx = static_cast<DownloadContext *>(userdata);
	if (ctx->thread && ctx->thread->isCancelled())
		return 0;
	return fwrite(ptr, size, nmemb, ctx->fp);
}

static int CurlXferInfo(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
{
	auto *ctx = static_cast<DownloadContext *>(clientp);
	if (ctx->thread && ctx->thread->isCancelled())
		return 1;

	uint64_t now = os_gettime_ns();
	int pct = (dltotal > 0) ? static_cast<int>((dlnow * 100) / dltotal) : 0;
	if (pct != ctx->lastPercent || (now - ctx->lastUiUpdateNs) >= 100000000ULL) {
		ctx->lastUiUpdateNs = now;
		ctx->lastPercent = pct;
		if (ctx->onProgress)
			ctx->onProgress(dlnow, dltotal);
	}
	return 0;
}

static bool FetchUrlToString(const std::string &url, std::string &outBody, AutoUpdateThread *thread,
			     std::string &outError)
{
	CURL *curl = curl_easy_init();
	if (!curl) {
		outError = "curl_easy_init failed";
		return false;
	}

	struct curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
	headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");

	DownloadContext progCtx;
	progCtx.thread = thread;

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "OBS-Lite-Updater/33.1.0");
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteString);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, CurlXferInfo);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progCtx);

	CURLcode res = curl_easy_perform(curl);
	long httpCode = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);

	if (res != CURLE_OK) {
		outError = curl_easy_strerror(res);
		return false;
	}
	if (httpCode != 200) {
		outError = "HTTP " + std::to_string(httpCode);
		return false;
	}
	return true;
}

static bool DownloadFileWithProgress(const std::string &url, const std::wstring &destPath, AutoUpdateThread *thread,
				     std::function<void(curl_off_t, curl_off_t)> onProgress, std::string &outError)
{
	FILE *fp = _wfopen(destPath.c_str(), L"wb");
	if (!fp) {
		outError = "Failed to open destination file";
		return false;
	}

	CURL *curl = curl_easy_init();
	if (!curl) {
		fclose(fp);
		outError = "curl_easy_init failed";
		return false;
	}

	DownloadContext ctx;
	ctx.fp = fp;
	ctx.thread = thread;
	ctx.onProgress = std::move(onProgress);

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "OBS-Lite-Updater/33.1.0");
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteFile);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, CurlXferInfo);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

	CURLcode res = curl_easy_perform(curl);
	long httpCode = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

	curl_easy_cleanup(curl);
	fclose(fp);

	if (res != CURLE_OK) {
		outError = curl_easy_strerror(res);
		return false;
	}
	if (httpCode != 200) {
		outError = "HTTP " + std::to_string(httpCode);
		return false;
	}
	return true;
}

static bool LaunchDetachedUpdateHelper(const std::wstring &packagePath, const std::wstring &installRoot,
				       const std::wstring &obsExePath, bool isSetupExe, bool isPortableMode)
{
	namespace fs = std::filesystem;
	fs::path tempDir = fs::path(packagePath).parent_path();
	fs::path scriptPath = tempDir / L"apply_obs_lite_update.ps1";

	static const char *kScript =
		"param(\r\n"
		"  [int]$ObsPid,\r\n"
		"  [string]$PackagePath,\r\n"
		"  [string]$TargetDir,\r\n"
		"  [string]$ExePath,\r\n"
		"  [string]$Mode,\r\n"
		"  [string]$PortableArg\r\n"
		")\r\n"
		"$ErrorActionPreference = 'Stop'\r\n"
		"$logPath = Join-Path (Split-Path -Parent $PSCommandPath) 'update.log'\r\n"
		"try {\r\n"
		"  for ($i = 0; $i -lt 150; $i++) {\r\n"
		"    if (-not (Get-Process -Id $ObsPid -ErrorAction SilentlyContinue)) { break }\r\n"
		"    Start-Sleep -Milliseconds 200\r\n"
		"  }\r\n"
		"  Start-Sleep -Milliseconds 400\r\n"
		"  if ($Mode -eq 'setup') {\r\n"
		"    $privFlag = '/ALLUSERS'\r\n"
		"    try {\r\n"
		"      $probe = Join-Path $TargetDir '.obs_lite_write_test'\r\n"
		"      [System.IO.File]::WriteAllText($probe, '1')\r\n"
		"      Remove-Item -LiteralPath $probe -Force -ErrorAction SilentlyContinue\r\n"
		"      $privFlag = '/CURRENTUSER'\r\n"
		"    } catch {}\r\n"
		"    $argStr = '/SILENT /SUPPRESSMSGBOXES /NORESTART /SP- /CLOSEAPPLICATIONS ' + $privFlag + ' /DIR=\"' + $TargetDir + '\" /relaunch=1'\r\n"
		"    $p = Start-Process -FilePath $PackagePath -ArgumentList $argStr -PassThru\r\n"
		"    $p.WaitForExit()\r\n"
		"    if ($p.ExitCode -ne 0) { throw \"Installer exited with code $($p.ExitCode)\" }\r\n"
		"  } else {\r\n"
		"    & tar.exe -xf $PackagePath -C $TargetDir\r\n"
		"    if ($LASTEXITCODE -ne 0) { throw \"tar.exe failed with exit code $LASTEXITCODE\" }\r\n"
		"    $wd = Split-Path -Parent $ExePath\r\n"
		"    if ($PortableArg -eq '1') {\r\n"
		"      Start-Process -FilePath $ExePath -ArgumentList '--portable' -WorkingDirectory $wd\r\n"
		"    } else {\r\n"
		"      Start-Process -FilePath $ExePath -WorkingDirectory $wd\r\n"
		"    }\r\n"
		"  }\r\n"
		"  Remove-Item -LiteralPath $PackagePath -Force -ErrorAction SilentlyContinue\r\n"
		"  Remove-Item -LiteralPath $logPath -Force -ErrorAction SilentlyContinue\r\n"
		"  Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue\r\n"
		"} catch {\r\n"
		"  [System.IO.File]::WriteAllText($logPath, $_.ToString())\r\n"
		"  exit 1\r\n"
		"}\r\n";

	{
		FILE *fp = _wfopen(scriptPath.c_str(), L"wb");
		if (!fp)
			return false;
		fwrite(kScript, 1, strlen(kScript), fp);
		fclose(fp);
	}

	wchar_t sysDir[MAX_PATH] = {};
	std::wstring psExe = L"powershell.exe";
	if (GetSystemDirectoryW(sysDir, static_cast<DWORD>(std::size(sysDir))) > 0) {
		psExe = std::wstring(sysDir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
	}

	std::wstring cmd = L"\"" + psExe + L"\" -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"";
	cmd += scriptPath.wstring();
	cmd += L"\" -ObsPid " + std::to_wstring(GetCurrentProcessId());
	cmd += L" -PackagePath \"" + packagePath + L"\"";
	cmd += L" -TargetDir \"" + installRoot + L"\"";
	cmd += L" -ExePath \"" + obsExePath + L"\"";
	cmd += isSetupExe ? L" -Mode setup" : L" -Mode portable";
	cmd += isPortableMode ? L" -PortableArg 1" : L" -PortableArg 0";

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION pi = {};

	std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
	cmdBuf.push_back(L'\0');

	/* Do NOT combine DETACHED_PROCESS with CREATE_NO_WINDOW (invalid Win32 flag combo for console hosts). */
	BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
				 CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi);
	if (!ok) {
		blog(LOG_WARNING, "[obs-lite-updater] CreateProcessW failed: %lu", GetLastError());
		return false;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
}

} // namespace

/* ------------------------------------------------------------------------ */

void AutoUpdateThread::infoMsg(const QString &title, const QString &text)
{
	if (!OBSBasic::Get() || OBSBasic::Get()->isClosing())
		return;
	OBSMessageBox::information(App()->GetMainWindow(), title, text);
}

void AutoUpdateThread::info(const QString &title, const QString &text)
{
	if (isCancelled() || !OBSBasic::Get() || OBSBasic::Get()->isClosing())
		return;
	QMetaObject::invokeMethod(this, &AutoUpdateThread::infoMsg, Qt::BlockingQueuedConnection, title, text);
}

void AutoUpdateThread::showProgressSlot(const QString &title, const QString &label)
{
	if (!OBSBasic::Get() || OBSBasic::Get()->isClosing())
		return;
	if (progressDlg) {
		progressDlg->close();
		progressDlg->deleteLater();
	}
	auto *dlg = new QProgressDialog(label, TrText("Cancel", "Annuler"), 0, 100, App()->GetMainWindow());
	dlg->setWindowTitle(title);
	dlg->setWindowModality(Qt::NonModal);
	dlg->setAutoClose(false);
	dlg->setAutoReset(false);
	dlg->setMinimumDuration(0);
	dlg->setMinimumWidth(420);
	dlg->setValue(0);
	connect(dlg, &QProgressDialog::canceled, this, [this]() { requestCancel(); });
	dlg->show();
	progressDlg = dlg;
}

void AutoUpdateThread::showProgress(const QString &title, const QString &label)
{
	if (isCancelled() || !OBSBasic::Get() || OBSBasic::Get()->isClosing())
		return;
	QMetaObject::invokeMethod(this, &AutoUpdateThread::showProgressSlot, Qt::BlockingQueuedConnection, title,
				  label);
}

void AutoUpdateThread::updateProgressSlot(int percent, const QString &label)
{
	if (progressDlg) {
		progressDlg->setValue(percent);
		progressDlg->setLabelText(label);
	}
}

void AutoUpdateThread::updateProgress(int percent, const QString &label)
{
	if (isCancelled())
		return;
	QMetaObject::invokeMethod(this, &AutoUpdateThread::updateProgressSlot, Qt::QueuedConnection, percent, label);
}

void AutoUpdateThread::closeProgressSlot()
{
	if (progressDlg) {
		progressDlg->hide();
		progressDlg->deleteLater();
		progressDlg = nullptr;
	}
}

void AutoUpdateThread::closeProgress()
{
	if (!OBSBasic::Get())
		return;
	QMetaObject::invokeMethod(this, &AutoUpdateThread::closeProgressSlot, Qt::BlockingQueuedConnection);
}

bool AutoUpdateThread::checkCanRestartNowSlot(const QString &tagName)
{
	OBSBasic *main = OBSBasic::Get();
	if (!main || main->isClosing())
		return false;

	if (!main->StreamingActive() && !main->RecordingActive())
		return true;

	QMessageBox::StandardButton res = OBSMessageBox::question(
		main, TrText("OBS Lite Update Ready", "Mise à jour OBS Lite prête"),
		TrText("OBS Lite %1 has finished downloading, but a stream or recording is currently active.\n\n"
		       "Install the update and restart OBS now?",
		       "OBS Lite %1 a fini de télécharger, mais un stream ou un enregistrement est en cours.\n\n"
		       "Installer la mise à jour et redémarrer OBS maintenant ?")
			.arg(tagName),
		QMessageBox::Yes | QMessageBox::No);
	return res == QMessageBox::Yes;
}

bool AutoUpdateThread::checkCanRestartNow(const QString &tagName)
{
	if (isCancelled() || !OBSBasic::Get() || OBSBasic::Get()->isClosing())
		return false;
	bool canRestart = false;
	QMetaObject::invokeMethod(this, &AutoUpdateThread::checkCanRestartNowSlot, Qt::BlockingQueuedConnection,
				  Q_RETURN_ARG(bool, canRestart), tagName);
	return canRestart;
}

void AutoUpdateThread::run()
try {
	struct FinishedTrigger {
		AutoUpdateThread *self;
		inline ~FinishedTrigger()
		{
			self->closeProgress();
			if (OBSBasic *main = OBSBasic::Get()) {
				QMetaObject::invokeMethod(main, &OBSBasic::updateCheckFinished, Qt::QueuedConnection);
			}
		}
	} finishedTrigger{this};

	const char *envUrl = std::getenv("OBS_LITE_UPDATE_URL");
	std::string apiUrl = (envUrl && *envUrl) ? envUrl : OBS_LITE_GITHUB_API_URL;

	const char *envTag = std::getenv("OBS_LITE_CURRENT_TAG");
	std::string currentTag = (envTag && *envTag) ? envTag : OBS_LITE_RELEASE_TAG;
	ObsLiteVersion currentVer = ParseObsLiteVersion(currentTag);

	std::string body;
	std::string err;
	if (!FetchUrlToString(apiUrl, body, this, err)) {
		if (!isCancelled()) {
			blog(LOG_WARNING, "[obs-lite-updater] Failed to check GitHub releases: %s", err.c_str());
			if (manualUpdate) {
				info(TrText("OBS Lite Update", "Mise à jour OBS Lite"),
				     TrText("Could not check GitHub for updates (%1).",
					    "Impossible de vérifier les mises à jour sur GitHub (%1).")
					     .arg(QString::fromStdString(err)));
			}
		}
		return;
	}

	nlohmann::json rel = nlohmann::json::parse(body);
	if (rel.value("draft", false) || rel.value("prerelease", false))
		return;

	std::string remoteTag = rel.value("tag_name", "");
	ObsLiteVersion remoteVer = ParseObsLiteVersion(remoteTag);
	if (!remoteVer.valid()) {
		blog(LOG_WARNING, "[obs-lite-updater] Invalid remote tag '%s'", remoteTag.c_str());
		return;
	}

	if (!(remoteVer > currentVer)) {
		blog(LOG_INFO, "[obs-lite-updater] Up to date (current=%s, latest=%s, edition=%s)", currentTag.c_str(),
		     remoteTag.c_str(), kObsLiteEdition);
		if (manualUpdate) {
			info(TrText("OBS Lite Update", "Mise à jour OBS Lite"),
			     TrText("You already have the latest version of OBS Lite (%1 - %2).",
				    "Vous avez déjà la dernière version d'OBS Lite (%1 - %2).")
				     .arg(QString::fromStdString(currentTag), QString::fromLatin1(kObsLiteEdition)));
		}
		return;
	}

	/* Detect install root & Installed vs Portable mode */
	wchar_t exePathBuf[MAX_PATH * 4] = {};
	DWORD exeLen = GetModuleFileNameW(nullptr, exePathBuf, static_cast<DWORD>(std::size(exePathBuf)));
	if (exeLen == 0 || exeLen >= std::size(exePathBuf))
		return;

	namespace fs = std::filesystem;
	fs::path obsExePath(exePathBuf);
	fs::path installRoot = obsExePath.parent_path().parent_path().parent_path();
	bool isPortable = App()->IsPortableMode();
	bool hasUninstaller = !isPortable && fs::exists(installRoot / L"unins000.exe");

	/* Select matching GitHub release asset */
	std::string assetName;
	std::string assetUrl;
	uint64_t assetSize = 0;
	bool assetIsSetup = false;

	auto findAsset = [&](bool wantSetup) -> bool {
		if (!rel.contains("assets") || !rel["assets"].is_array())
			return false;
		for (const auto &a : rel["assets"]) {
			std::string name = a.value("name", "");
			std::string dl = a.value("browser_download_url", "");
			uint64_t sz = a.value("size", uint64_t(0));
			if (name.empty() || dl.empty())
				continue;
			if (!ContainsCaseInsensitive(name, kObsLiteEdition))
				continue;
			if (wantSetup && EndsWithCaseInsensitive(name, "-Setup.exe")) {
				assetName = name;
				assetUrl = dl;
				assetSize = sz;
				assetIsSetup = true;
				return true;
			}
			if (!wantSetup && EndsWithCaseInsensitive(name, ".zip")) {
				assetName = name;
				assetUrl = dl;
				assetSize = sz;
				assetIsSetup = false;
				return true;
			}
		}
		return false;
	};

	bool found = hasUninstaller ? (findAsset(true) || findAsset(false)) : findAsset(false);
	if (!found) {
		blog(LOG_WARNING, "[obs-lite-updater] No matching %s asset found in release %s", kObsLiteEdition,
		     remoteTag.c_str());
		if (manualUpdate) {
			info(TrText("OBS Lite Update", "Mise à jour OBS Lite"),
			     TrText("OBS Lite %1 was found on GitHub, but no matching %2 package is attached yet.",
				    "OBS Lite %1 a été détecté sur GitHub, mais aucun paquet %2 n'est encore attaché.")
				     .arg(QString::fromStdString(remoteTag), QString::fromLatin1(kObsLiteEdition)));
		}
		return;
	}

	std::string expectedSha256 = ExtractSha256FromBody(rel.value("body", ""), assetName);
	blog(LOG_INFO, "[obs-lite-updater] New version %s available! Downloading %s (mode=%s, size=%llu)",
	     remoteTag.c_str(), assetName.c_str(), assetIsSetup ? "setup" : "portable",
	     static_cast<unsigned long long>(assetSize));

	wchar_t tempBase[MAX_PATH * 2] = {};
	if (GetTempPathW(static_cast<DWORD>(std::size(tempBase)), tempBase) == 0)
		return;

	fs::path updateDir = fs::path(tempBase) / L"OBS-Lite-Update";
	std::error_code ec;
	fs::create_directories(updateDir, ec);

	fs::path finalPath = updateDir / fs::path(assetName);
	fs::path partPath = finalPath;
	partPath += L".part";

	QString qTag = QString::fromStdString(remoteTag);
	QString qEd = QString::fromLatin1(kObsLiteEdition);
	showProgress(TrText("OBS Lite Auto-Update", "Mise à jour automatique OBS Lite"),
		     TrText("Downloading OBS Lite %1 (%2)...", "Téléchargement d'OBS Lite %1 (%2)...").arg(qTag, qEd));

	auto onProgress = [this, qTag, qEd](curl_off_t dlNow, curl_off_t dlTotal) {
		int pct = (dlTotal > 0) ? static_cast<int>((dlNow * 100) / dlTotal) : 0;
		double nowMb = static_cast<double>(dlNow) / (1024.0 * 1024.0);
		double totMb = static_cast<double>(dlTotal) / (1024.0 * 1024.0);
		QString lbl =
			(dlTotal > 0)
				? TrText("Downloading OBS Lite %1 (%2)... %3 / %4 MB (%5%)",
					 "Téléchargement d'OBS Lite %1 (%2)... %3 / %4 Mo (%5 %)")
					  .arg(qTag, qEd, QString::number(nowMb, 'f', 1),
					       QString::number(totMb, 'f', 1), QString::number(pct))
				: TrText("Downloading OBS Lite %1 (%2)... %3 MB",
					 "Téléchargement d'OBS Lite %1 (%2)... %3 Mo")
					  .arg(qTag, qEd, QString::number(nowMb, 'f', 1));
		updateProgress(pct, lbl);
	};

	if (!DownloadFileWithProgress(assetUrl, partPath.wstring(), this, onProgress, err)) {
		fs::remove(partPath, ec);
		if (!isCancelled()) {
			blog(LOG_WARNING, "[obs-lite-updater] Download failed: %s", err.c_str());
			closeProgress();
			if (manualUpdate) {
				info(TrText("OBS Lite Update Failed", "Échec de la mise à jour OBS Lite"),
				     TrText("Failed to download update (%1).",
					    "Échec du téléchargement de la mise à jour (%1).")
					     .arg(QString::fromStdString(err)));
			}
		}
		return;
	}

	if (isCancelled()) {
		fs::remove(partPath, ec);
		return;
	}

	updateProgress(100, TrText("Verifying download integrity...", "Vérification de l'intégrité du fichier..."));

	uint64_t actualSize = fs::file_size(partPath, ec);
	bool validSize = !ec && actualSize > 1024 * 1024 && (assetSize == 0 || actualSize == assetSize);
	bool validMagic = VerifyFileMagic(partPath.wstring(), assetIsSetup);
	bool validHash = true;
	if (!expectedSha256.empty()) {
		std::string actualSha256 = ComputeFileSha256(partPath.wstring());
		validHash = (!actualSha256.empty() && actualSha256 == expectedSha256);
		if (!validHash) {
			blog(LOG_ERROR, "[obs-lite-updater] SHA-256 mismatch! expected=%s actual=%s",
			     expectedSha256.c_str(), actualSha256.c_str());
		}
	}

	if (!validSize || !validMagic || !validHash) {
		fs::remove(partPath, ec);
		closeProgress();
		info(TrText("OBS Lite Update Failed", "Échec de la mise à jour OBS Lite"),
		     TrText("The downloaded update package failed integrity verification and was discarded.",
			    "Le fichier de mise à jour téléchargé n'a pas passé la vérification d'intégrité et a été supprimé."));
		return;
	}

	fs::remove(finalPath, ec);
	fs::rename(partPath, finalPath, ec);
	if (ec) {
		fs::remove(partPath, ec);
		return;
	}

	closeProgress();

	if (!checkCanRestartNow(qTag)) {
		blog(LOG_INFO, "[obs-lite-updater] Update deferred by user while stream/recording active.");
		return;
	}

	if (!LaunchDetachedUpdateHelper(finalPath.wstring(), installRoot.wstring(), obsExePath.wstring(), assetIsSetup,
					isPortable)) {
		info(TrText("OBS Lite Update Failed", "Échec de la mise à jour OBS Lite"),
		     TrText("Could not start the update installer.",
			    "Impossible de lancer l'installation de la mise à jour."));
		return;
	}

	blog(LOG_INFO, "[obs-lite-updater] Update helper started, closing OBS to apply %s...", remoteTag.c_str());
	if (OBSBasic *main = OBSBasic::Get()) {
		QMetaObject::invokeMethod(main, &OBSBasic::close, Qt::QueuedConnection);
	}
} catch (const std::exception &e) {
	blog(LOG_WARNING, "[obs-lite-updater] Exception: %s", e.what());
}
