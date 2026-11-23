#include "PoolConfig.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>

#include "../hash/sha256.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

const std::uint64_t kMaxCapability = 1ull << 41;

std::string lower(const std::string& s) {
	std::string out = s;
	for (std::size_t i = 0; i < out.size(); ++i) {
		out[i] = (char)std::tolower((unsigned char)out[i]);
	}
	return out;
}

std::string hostname() {
	char buf[256];
	buf[0] = '\0';
#ifdef _WIN32
	DWORD size = (DWORD)sizeof(buf);
	if (!GetComputerNameA(buf, &size)) buf[0] = '\0';
	buf[sizeof(buf) - 1] = '\0';
#else
	if (gethostname(buf, sizeof(buf) - 1) != 0) buf[0] = '\0';
	buf[sizeof(buf) - 1] = '\0';
#endif
	std::string name(buf);
	if (name.empty()) name = "worker";
	return name;
}

std::string sanitizeWorkerName(const std::string& in) {
	std::string out;
	for (std::size_t i = 0; i < in.size() && out.size() < 48; ++i) {
		char c = in[i];
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
			c == '-' || c == '_' || c == '.') {
			out.push_back(c);
		} else if (c == ' ') {
			out.push_back('-');
		}
	}
	if (out.empty()) out = "worker";
	return out;
}

} // namespace

PoolConfig::PoolConfig()
	: capability(1ull << 40), powOptIn(true), heartbeatSeconds(30), gpuIndex(0), targetPuzzle(0),
	healthPath("/api/health"), statusPath("/api/status"), authPath("/api/auth"),
	claimPath("/api/chunks/claim"), heartbeatPath("/api/chunks/{id}/heartbeat"),
	donePath("/api/chunks/{id}/done"), powPath("/api/pow"), winPath("/api/win"),
	releasePath("/api/chunks/{id}/release"),
	hasIdentity(false), checkCompressedPk(true), checkUncompressedPk(false) {}

std::string PoolConfig::trim(const std::string& s) {
	std::size_t start = s.find_first_not_of(" \t\r\n");
	if (start == std::string::npos) return std::string();
	std::size_t end = s.find_last_not_of(" \t\r\n");
	return s.substr(start, end - start + 1);
}

std::string PoolConfig::stripComment(const std::string& line) {
	bool inString = false;
	bool escaped = false;
	for (std::size_t i = 0; i < line.size(); ++i) {
		char c = line[i];
		if (inString) {
			if (escaped) {
				escaped = false;
			} else if (c == '\\') {
				escaped = true;
			} else if (c == '"') {
				inString = false;
			}
		} else {
			if (c == '"') inString = true;
			else if (c == '#') return line.substr(0, i);
		}
	}
	return line;
}

std::string PoolConfig::unquote(const std::string& value) {
	std::string v = trim(value);
	if (v.size() >= 2 && v[0] == '"' && v[v.size() - 1] == '"') {
		// Windows paths are common in identity_file / config values.  A raw
		// C:\Users\... would otherwise eat the backslashes as TOML escapes.
		if (v.size() >= 4 &&
			(((v[1] >= 'A' && v[1] <= 'Z') || (v[1] >= 'a' && v[1] <= 'z')) && v[2] == ':' && v[3] == '\\')) {
			return v.substr(1, v.size() - 2);
		}
		std::string out;
		out.reserve(v.size());
		for (std::size_t i = 1; i + 1 < v.size(); ++i) {
			char c = v[i];
			if (c == '\\' && i + 2 < v.size()) {
				char e = v[++i];
				switch (e) {
				case 'n': out.push_back('\n'); break;
				case 't': out.push_back('\t'); break;
				case 'r': out.push_back('\r'); break;
				case '"': out.push_back('"'); break;
				case '\\': out.push_back('\\'); break;
				default: out.push_back('\\'); out.push_back(e); break;
				}
			} else {
				out.push_back(c);
			}
		}
		return out;
	}
	if (v.size() >= 2 && v[0] == '\'' && v[v.size() - 1] == '\'') {
		return v.substr(1, v.size() - 2);
	}
	return v;
}

bool PoolConfig::parseUInt64(const std::string& text, std::uint64_t& out) {
	std::string s;
	for (std::size_t i = 0; i < text.size(); ++i) {
		char c = text[i];
		if (c == '_' || c == ',' || c == ' ') continue;
		s.push_back(c);
	}
	if (s.empty()) return false;

	std::size_t caret = s.find('^');
	if (caret != std::string::npos) {
		std::string baseStr = s.substr(0, caret);
		std::string expStr = s.substr(caret + 1);
		std::uint64_t base = 0;
		std::uint64_t exp = 0;
		if (!parseUInt64(baseStr, base) || !parseUInt64(expStr, exp)) return false;
		if (base < 2 || exp > 63) return false;
		std::uint64_t v = 1;
		for (std::uint64_t i = 0; i < exp; ++i) {
			if (v > (~0ull) / base) return false;
			v *= base;
		}
		out = v;
		return true;
	}

	int base = 10;
	const char* p = s.c_str();
	if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		p += 2;
	}
	char* end = NULL;
	unsigned long long v = std::strtoull(p, &end, base);
	if (end == NULL || *end != '\0' || end == p) return false;
	out = (std::uint64_t)v;
	return true;
}

PoolConfig PoolConfig::loadFromFile(const std::string& path, std::string& error) {
	PoolConfig cfg;
	cfg.configPath = path;

	std::ifstream file(path.c_str(), std::ios::binary);
	if (!file.is_open()) {
		error = "cannot open config file: " + path;
		return cfg;
	}

	std::stringstream buffer;
	buffer << file.rdbuf();
	std::string content = buffer.str();
	if (content.size() >= 3 && (unsigned char)content[0] == 0xEF &&
		(unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF) {
		content.erase(0, 3);
	}

	std::map<std::string, std::string> values;
	std::string section;
	std::string line;
	std::istringstream lines(content);
	int lineNo = 0;
	while (std::getline(lines, line)) {
		++lineNo;
		line = stripComment(line);
		line = trim(line);
		if (line.empty()) continue;
		if (line[0] == '[') {
			std::size_t end = line.find(']');
			if (end == std::string::npos) {
				error = "line " + std::to_string(lineNo) + ": malformed section header";
				return cfg;
			}
			section = trim(line.substr(1, end - 1));
			continue;
		}
		std::size_t eq = line.find('=');
		if (eq == std::string::npos) continue; // ignore non key/value lines
		std::string key = trim(line.substr(0, eq));
		std::string value = unquote(line.substr(eq + 1));
		if (key.empty()) continue;
		values[section + "." + key] = value;
	}

	// ---- remote ----
	const char* uriKeys[] = { "remote.uri", "remote.url", "remote.base_url", "hub.uri" };
	for (std::size_t i = 0; i < sizeof(uriKeys) / sizeof(uriKeys[0]); ++i) {
		std::map<std::string, std::string>::const_iterator it = values.find(uriKeys[i]);
		if (it != values.end() && !it->second.empty()) { cfg.remoteUri = it->second; break; }
	}

	const char* workerKeys[] = { "remote.worker_name", "remote.name", "pool.worker_name" };
	for (std::size_t i = 0; i < sizeof(workerKeys) / sizeof(workerKeys[0]); ++i) {
		std::map<std::string, std::string>::const_iterator it = values.find(workerKeys[i]);
		if (it != values.end() && !it->second.empty()) { cfg.workerName = it->second; break; }
	}
	if (cfg.workerName.empty()) cfg.workerName = "vanity-" + sanitizeWorkerName(hostname());

	std::map<std::string, std::string>::const_iterator it;
	bool capabilitySet = false;
	if ((it = values.find("remote.capability")) != values.end()) {
		std::uint64_t v = 0;
		if (parseUInt64(it->second, v)) {
			cfg.capability = v;
			capabilitySet = true;
		}
	}
	if ((it = values.find("remote.capability_bits")) != values.end()) {
		std::uint64_t bits = 0;
		if (parseUInt64(it->second, bits) && bits > 0 && bits <= 63) {
			cfg.capability = 1ull << bits;
			capabilitySet = true;
		}
	}
	// luckfind compatibility: a config.toml shared with luckfind may carry its
	// per-claim GPU rotation budget instead of [remote] capability.  Use it as
	// the capability when no explicit capability/capability_bits was given; an
	// explicit [remote] capability always wins.  0 means "no rotation" in
	// luckfind, so it is ignored here (the default capability stays in force).
	if (!capabilitySet) {
		const char* rotateKeys[] = {
			".gpu_rotate_keys", "gpu_rotate_keys",
			"rotation.gpu_rotate_keys", "remote.gpu_rotate_keys"
		};
		for (std::size_t i = 0; i < sizeof(rotateKeys) / sizeof(rotateKeys[0]); ++i) {
			it = values.find(rotateKeys[i]);
			if (it == values.end()) continue;
			std::uint64_t v = 0;
			if (parseUInt64(it->second, v) && v > 0) {
				cfg.capability = v;
				break;
			}
		}
	}
	if (cfg.capability > kMaxCapability) cfg.capability = kMaxCapability;

	it = values.find("remote.pow");
	if (it == values.end()) it = values.find("remote.pow_mode");
	if (it != values.end()) {
		std::string v = lower(trim(it->second));
		cfg.powOptIn = !(v == "false" || v == "0" || v == "no" || v == "off");
	}

	if ((it = values.find("remote.heartbeat_seconds")) != values.end()) {
		cfg.heartbeatSeconds = std::atoi(it->second.c_str());
	}
	if ((it = values.find("remote.gpu_index")) != values.end()) {
		cfg.gpuIndex = std::atoi(it->second.c_str());
	} else if ((it = values.find("gpu.index")) != values.end()) {
		cfg.gpuIndex = std::atoi(it->second.c_str());
	}
	if ((it = values.find("remote.puzzle")) != values.end()) {
		cfg.targetPuzzle = std::atoi(it->second.c_str());
	} else if ((it = values.find("pool.puzzle")) != values.end()) {
		cfg.targetPuzzle = std::atoi(it->second.c_str());
	}

	struct PathKey { const char* key; std::string* dst; };
	PathKey pathKeys[] = {
		{ "remote.health_path", &cfg.healthPath },
		{ "remote.status_path", &cfg.statusPath },
		{ "remote.auth_path", &cfg.authPath },
		{ "remote.claim_path", &cfg.claimPath },
		{ "remote.heartbeat_path", &cfg.heartbeatPath },
		{ "remote.done_path", &cfg.donePath },
		{ "remote.pow_path", &cfg.powPath },
		{ "remote.win_path", &cfg.winPath },
		{ "remote.release_path", &cfg.releasePath },
	};
	for (std::size_t i = 0; i < sizeof(pathKeys) / sizeof(pathKeys[0]); ++i) {
		it = values.find(pathKeys[i].key);
		if (it != values.end() && !it->second.empty()) *pathKeys[i].dst = it->second;
	}

	// ---- identity ----
	const char* secretKeys[] = {
		"identity.nsec", "identity.secret_key", "identity.private_key",
		"identity.npub_private_key", "remote.nsec", "remote.secret_key"
	};
	for (std::size_t i = 0; i < sizeof(secretKeys) / sizeof(secretKeys[0]); ++i) {
		it = values.find(secretKeys[i]);
		if (it != values.end() && !it->second.empty()) { cfg.secretInput = it->second; break; }
	}

	const char* pubKeys[] = {
		"identity.npub", "identity.pubkey", "identity.public_key",
		"remote.npub", "remote.pubkey"
	};
	for (std::size_t i = 0; i < sizeof(pubKeys) / sizeof(pubKeys[0]); ++i) {
		it = values.find(pubKeys[i]);
		if (it != values.end() && !it->second.empty()) { cfg.clientPubkeyInput = it->second; break; }
	}

	const char* hubKeys[] = {
		"identity.hub_npub", "identity.hub_pubkey", "identity.hub_public_key",
		"remote.hub_npub", "remote.hub_pubkey", "remote.hub_public_key",
		"hub.npub", "hub.pubkey", "hub.public_key"
	};
	for (std::size_t i = 0; i < sizeof(hubKeys) / sizeof(hubKeys[0]); ++i) {
		it = values.find(hubKeys[i]);
		if (it != values.end() && !it->second.empty()) { cfg.hubPubkeyInput = it->second; break; }
	}

	it = values.find("identity.hub_npub_sha256");
	if (it == values.end()) it = values.find("remote.hub_npub_sha256");
	if (it != values.end()) cfg.hubNpubSha256 = trim(it->second);

	// Optional lanhub identity.json (same schema as the Python worker).  Inline
	// [identity] keys above win; the file is the opt-in fallback, matching the
	// hub's "identity.json present => auth track" convention.
	cfg.identityFile = "identity.json";
	it = values.find("identity.identity_file");
	if (it == values.end()) it = values.find("identity.file");
	if (it != values.end() && !it->second.empty()) cfg.identityFile = it->second;

	cfg.hasIdentity = !cfg.secretInput.empty() || !cfg.clientPubkeyInput.empty();

	// Resolve paths relative to the config file's directory.
	{
		std::size_t slash = path.find_last_of("/\\");
		std::string dir = (slash == std::string::npos) ? std::string() : path.substr(0, slash + 1);
		if (!cfg.identityFile.empty() && cfg.identityFile[0] != '/' &&
			!(cfg.identityFile.size() > 1 && cfg.identityFile[1] == ':')) {
			cfg.identityFile = dir + cfg.identityFile;
		}
		if (!cfg.identityFile.empty()) {
			FILE* f = fopen(cfg.identityFile.c_str(), "rb");
			if (f) {
				fclose(f);
				cfg.hasIdentity = true;
			}
		}
	}

	// ---- btc ----
	if ((it = values.find("btc.check_compressed_pk")) != values.end()) {
		std::string v = lower(trim(it->second));
		cfg.checkCompressedPk = !(v == "false" || v == "0" || v == "no");
	}
	if ((it = values.find("btc.check_uncompressed_pk")) != values.end()) {
		std::string v = lower(trim(it->second));
		cfg.checkUncompressedPk = (v == "true" || v == "1" || v == "yes");
	}

	// Normalize the base URL (drop a trailing slash).
	while (!cfg.remoteUri.empty() && cfg.remoteUri[cfg.remoteUri.size() - 1] == '/') {
		cfg.remoteUri.erase(cfg.remoteUri.size() - 1);
	}

	error.clear();
	return cfg;
}

bool PoolConfig::validate(std::string& error) const {
	if (remoteUri.empty()) {
		error = "[remote] uri is required (e.g. uri = \"http://192.168.18.69:42069\")";
		return false;
	}
	if (remoteUri.compare(0, 7, "http://") != 0 && remoteUri.compare(0, 8, "https://") != 0) {
		error = "[remote] uri must start with http:// or https://";
		return false;
	}
	if (capability == 0) {
		error = "[remote] capability must be > 0";
		return false;
	}
	if (capability > kMaxCapability) {
		error = "[remote] capability exceeds lanhub's maximum of 2^41";
		return false;
	}
	if (heartbeatSeconds < 5 || heartbeatSeconds > 600) {
		error = "[remote] heartbeat_seconds must be between 5 and 600";
		return false;
	}
	const std::string* paths[] = {
		&healthPath, &statusPath, &authPath, &claimPath, &heartbeatPath,
		&donePath, &powPath, &winPath, &releasePath
	};
	for (std::size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
		if (paths[i]->empty() || (*paths[i])[0] != '/') {
			error = "endpoint path must start with '/': " + *paths[i];
			return false;
		}
	}
	if (!hasIdentity) {
		// Anonymous nickname track remains legal (hub serves it), but pow tasks
		// are only mounted for registered pubkeys, so warn loudly in main.
	}
	error.clear();
	return true;
}

std::string PoolConfig::urlFor(const std::string& pathTemplate, long long chunkId) const {
	std::string path = pathTemplate;
	if (chunkId > 0) {
		const std::string id = std::to_string(chunkId);
		std::size_t pos = 0;
		while ((pos = path.find("{id}", pos)) != std::string::npos) {
			path.replace(pos, 4, id);
			pos += id.size();
		}
		pos = 0;
		while ((pos = path.find("{chunk_id}", pos)) != std::string::npos) {
			path.replace(pos, 10, id);
			pos += id.size();
		}
	}
	return remoteUri + path;
}

std::string PoolConfig::sha256Hex(const std::string& input) {
	unsigned char digest[32];
	const void* p = input.empty() ? (const void*)"" : (const void*)input.data();
	sha256((uint8_t*)p, (int)input.size(), digest);
	static const char* digits = "0123456789abcdef";
	std::string out;
	out.resize(64);
	for (int i = 0; i < 32; ++i) {
		out[2 * i] = digits[(digest[i] >> 4) & 0x0F];
		out[2 * i + 1] = digits[digest[i] & 0x0F];
	}
	return out;
}
