#include "LanHubHttp.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#endif

namespace {

#ifdef _WIN32

std::wstring widen(const std::string& s) {
	if (s.empty()) return std::wstring();
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
	if (n <= 0) return std::wstring();
	std::wstring out;
	out.resize((std::size_t)n);
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
	return out;
}

bool parseUrl(const std::string& url, bool& secure, std::wstring& host, int& port, std::wstring& path) {
	secure = false;
	std::string rest;
	if (url.compare(0, 7, "http://") == 0) {
		rest = url.substr(7);
		port = 80;
	} else if (url.compare(0, 8, "https://") == 0) {
		rest = url.substr(8);
		secure = true;
		port = 443;
	} else {
		return false;
	}

	std::size_t slash = rest.find_first_of("/?");
	std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
	std::string tail = (slash == std::string::npos) ? "/" : rest.substr(slash);
	if (tail[0] == '?') tail = "/" + tail;

	if (authority.empty()) return false;
	std::string hostPart = authority;
	std::size_t colon = authority.rfind(':');
	if (colon != std::string::npos && authority.find(']') == std::string::npos) {
		hostPart = authority.substr(0, colon);
		std::string portStr = authority.substr(colon + 1);
		if (!portStr.empty()) port = std::atoi(portStr.c_str());
	}
	if (hostPart.empty()) return false;

	host = widen(hostPart);
	path = widen(tail);
	return true;
}

std::string winHttpErrorText(DWORD code) {
	wchar_t* buf = NULL;
	DWORD len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
		FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, (LPWSTR)&buf, 0, NULL);
	std::string out;
	if (len && buf) {
		int n = WideCharToMultiByte(CP_UTF8, 0, buf, (int)len, NULL, 0, NULL, NULL);
		if (n > 0) {
			out.resize((std::size_t)n);
			WideCharToMultiByte(CP_UTF8, 0, buf, (int)len, &out[0], n, NULL, NULL);
		}
	}
	if (buf) LocalFree(buf);
	return out;
}

#endif // _WIN32

#ifndef _WIN32
static size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
	std::string* out = (std::string*)userdata;
	out->append(ptr, size * nmemb);
	return size * nmemb;
}
#endif

} // namespace

HttpResult LanHubHttp::request(const std::string& method, const std::string& url,
	const std::string& body, int timeoutMs) {
	HttpResult result;

#ifdef _WIN32
	bool secure = false;
	std::wstring host;
	std::wstring path;
	int port = 0;
	if (!parseUrl(url, secure, host, port, path)) {
		result.error = "invalid URL: " + url;
		return result;
	}

	HINTERNET session = WinHttpOpen(L"VanitySearch-lanhub/1.0",
		WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!session) {
		result.error = "WinHttpOpen failed: " + winHttpErrorText(GetLastError());
		return result;
	}

	WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

	HINTERNET connect = WinHttpConnect(session, host.c_str(), (INTERNET_PORT)port, 0);
	if (!connect) {
		result.error = "WinHttpConnect failed: " + winHttpErrorText(GetLastError());
		WinHttpCloseHandle(session);
		return result;
	}

	std::wstring verb = widen(method);
	HINTERNET req = WinHttpOpenRequest(connect, verb.c_str(), path.c_str(), NULL,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
		secure ? WINHTTP_FLAG_SECURE : 0);
	if (!req) {
		result.error = "WinHttpOpenRequest failed: " + winHttpErrorText(GetLastError());
		WinHttpCloseHandle(connect);
		WinHttpCloseHandle(session);
		return result;
	}

	std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
	BOOL sent = WinHttpSendRequest(req, headers.c_str(), (DWORD)-1L,
		body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(),
		(DWORD)body.size(), (DWORD)body.size(), 0);
	if (!sent) {
		result.error = "WinHttpSendRequest failed: " + winHttpErrorText(GetLastError());
		WinHttpCloseHandle(req);
		WinHttpCloseHandle(connect);
		WinHttpCloseHandle(session);
		return result;
	}

	if (!WinHttpReceiveResponse(req, NULL)) {
		result.error = "WinHttpReceiveResponse failed: " + winHttpErrorText(GetLastError());
		WinHttpCloseHandle(req);
		WinHttpCloseHandle(connect);
		WinHttpCloseHandle(session);
		return result;
	}

	DWORD status = 0;
	DWORD statusLen = sizeof(status);
	if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
		WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen, WINHTTP_NO_HEADER_INDEX)) {
		result.error = "WinHttpQueryHeaders failed: " + winHttpErrorText(GetLastError());
		WinHttpCloseHandle(req);
		WinHttpCloseHandle(connect);
		WinHttpCloseHandle(session);
		return result;
	}

	std::string responseBody;
	char buffer[8192];
	for (;;) {
		DWORD avail = 0;
		if (!WinHttpQueryDataAvailable(req, &avail)) {
			result.error = "WinHttpQueryDataAvailable failed: " + winHttpErrorText(GetLastError());
			WinHttpCloseHandle(req);
			WinHttpCloseHandle(connect);
			WinHttpCloseHandle(session);
			return result;
		}
		if (avail == 0) break;
		DWORD toRead = avail > sizeof(buffer) ? (DWORD)sizeof(buffer) : avail;
		DWORD read = 0;
		if (!WinHttpReadData(req, buffer, toRead, &read)) {
			result.error = "WinHttpReadData failed: " + winHttpErrorText(GetLastError());
			WinHttpCloseHandle(req);
			WinHttpCloseHandle(connect);
			WinHttpCloseHandle(session);
			return result;
		}
		if (read == 0) break;
		responseBody.append(buffer, read);
	}

	WinHttpCloseHandle(req);
	WinHttpCloseHandle(connect);
	WinHttpCloseHandle(session);

	result.status = (long)status;
	result.body = responseBody;
	result.transportOk = true;
	return result;

#else // POSIX / libcurl
	struct CurlGlobal {
		CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
	};
	static CurlGlobal curlGlobal;

	CURL* curl = curl_easy_init();
	if (!curl) {
		result.error = "curl_easy_init failed";
		return result;
	}

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)timeoutMs);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);

	char errBuf[CURL_ERROR_SIZE];
	errBuf[0] = '\0';
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errBuf);

	struct curl_slist* headers = NULL;
	headers = curl_slist_append(headers, "Content-Type: application/json");
	headers = curl_slist_append(headers, "Accept: application/json");
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

	if (method == "POST") {
		curl_easy_setopt(curl, CURLOPT_POST, 1L);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
	} else if (method != "GET") {
		curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
	}

	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);

	CURLcode code = curl_easy_perform(curl);
	curl_slist_free_all(headers);
	if (code != CURLE_OK) {
		result.error = std::string("curl: ") + (errBuf[0] ? errBuf : curl_easy_strerror(code));
		curl_easy_cleanup(curl);
		return result;
	}

	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	curl_easy_cleanup(curl);

	result.status = status;
	result.transportOk = true;
	return result;
#endif
}
