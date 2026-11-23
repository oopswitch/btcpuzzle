// Configuration for the lanhub pool client.
//
// Replaces pool.conf: the client now speaks the lanhub protocol, so the only
// things it needs are the hub base URL + endpoint paths, the client identity
// (npub / nsec) and the pinned hub public key.  All of them come from a TOML
// file (config.toml by default):
//
//   [remote]
//   uri = "http://192.168.18.69:42069"
//   worker_name = "pc-1"
//   capability = 1099511627776        # keys per claim (2^40)
//   pow = true                        # claim with "pow": true (auth track)
//
//   [identity]
//   nsec = "nsec1..."                 # client private key (or secret_key hex)
//   hub_npub = "npub1..."             # hub public key (pin)
//
// Every endpoint path can be overridden as well; see config.example.toml.

#ifndef POOL_CONFIG_H
#define POOL_CONFIG_H

#include <cstdint>
#include <string>

#define POOL_VERSION "v2.0.0-lanhub"

class PoolConfig {
public:
	// [remote]
	std::string remoteUri;
	std::string workerName;
	std::uint64_t capability;
	bool powOptIn;        // claim with "pow": true (auth track only)
	int heartbeatSeconds;
	int gpuIndex;
	int targetPuzzle; // 0 = take the puzzle number from /api/status
	std::string gpuName;
	std::string configPath;

	// Endpoint paths (relative to remoteUri).  Configurable per the iteration
	// requirement; the defaults match lanhub's documented API.
	std::string healthPath;
	std::string statusPath;
	std::string authPath;
	std::string claimPath;
	std::string heartbeatPath;
	std::string donePath;
	std::string powPath;
	std::string winPath;
	std::string releasePath;

	// [identity] -- raw values as written in the config; PoolClient normalizes
	// them (hex or npub/nsec bech32) and refuses to start on a mismatch.
	std::string secretInput;
	std::string clientPubkeyInput;
	std::string hubPubkeyInput;
	std::string hubNpubSha256;
	std::string identityFile;
	bool hasIdentity;

	// [btc]
	bool checkCompressedPk;
	bool checkUncompressedPk;

	PoolConfig();

	static PoolConfig loadFromFile(const std::string& path, std::string& error);
	bool validate(std::string& error) const;

	// remoteUri + endpoint template, with {id} / {chunk_id} substituted.
	std::string urlFor(const std::string& pathTemplate, long long chunkId = 0) const;

	static std::string trim(const std::string& s);
	static std::string sha256Hex(const std::string& input);
	static bool parseUInt64(const std::string& text, std::uint64_t& out);

private:
	static std::string stripComment(const std::string& line);
	static std::string unquote(const std::string& value);
};

#endif // POOL_CONFIG_H
