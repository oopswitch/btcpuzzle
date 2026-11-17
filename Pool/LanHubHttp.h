// Thin HTTP transport for the lanhub client.
//
// Windows: WinHTTP (no libcurl dependency, so a plain MSVC + CUDA build works).
// POSIX  : libcurl, which the existing Makefile already links.
//
// Only plain JSON request/response is needed.  HTTP error codes are *not*
// transport errors: 4xx bodies carry lanhub's `{"detail": ...}` and must be
// surfaced to the caller.

#ifndef LANHUB_HTTP_H
#define LANHUB_HTTP_H

#include <string>

struct HttpResult {
	long status;
	bool transportOk;
	std::string body;
	std::string error;

	HttpResult() : status(0), transportOk(false) {}
};

class LanHubHttp {
public:
	static HttpResult request(const std::string& method, const std::string& url,
		const std::string& body, int timeoutMs = 15000);
};

#endif // LANHUB_HTTP_H
