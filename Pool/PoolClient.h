// lanhub pool client.
//
// This replaces the btcpuzzle.info HTTP client.  The scanning core is untouched:
// the client still hands VanitySearch a keyspace window plus a list of target
// addresses, and proof keys are still collected from the normal key-found
// callback.  What changed is where the window and the targets come from:
//
//   POST /api/auth            once, proves the client's npub and learns the hub
//   GET  /api/status          target address / puzzle number / solved / pow flag
//   POST /api/chunks/claim    window [current,end) + optional pow task
//   POST /api/chunks/{id}/heartbeat   keep the lease alive
//   POST /api/pow             submit SHA256(sorted 32B proof keys) on success
//   POST /api/win             report a real target hit (with private key)
//   POST /api/chunks/{id}/release     give the window back on failure
//
// All business POSTs are sealed with the lanhub v2 static ECDH envelope once
// auth succeeded (see LanHubCrypto).  Endpoints, identity keys and capability
// come from PoolConfig, never from compiled-in constants.

#ifndef POOL_CLIENT_H
#define POOL_CLIENT_H

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "LanHubJson.h"
#include "LanHubTypes.h"
#include "PoolConfig.h"

class Secp256K1;
class LanHubCrypto;

// Telemetry carried on every heartbeat (lanhub §6).  keys is the number of
// keys this process has scanned so far; rate is the current scan rate in
// keys/s (the same smoothed figure the terminal prints).
struct PoolProgress {
	unsigned long long keys;
	double rate;
	PoolProgress() : keys(0), rate(0.0) {}
};

class PoolClient {
public:
	PoolClient(const PoolConfig& cfg, Secp256K1* secp);
	~PoolClient();

	// Normalizes identity, authenticates (when configured) and fetches /api/status.
	bool init(std::string& error);

	// Re-run auth + status (e.g. the hub restarted or the first init failed).
	bool reconnect(std::string& error);

	bool fetchStatus(LanHubStatus& status, std::string& error);
	bool claim(LanHubClaim& claim, std::string& error);

	// Claim lifecycle.  beginChunk clears the found-key cache and starts the
	// heartbeat thread; endChunk stops it.
	void beginChunk(const LanHubChunk& chunk);
	void endChunk();
	bool heartbeatNow(std::string& error);

	// Source for the heartbeat's keys/rate telemetry.  Called from the
	// heartbeat thread (and from heartbeatNow) while the embedder's scan runs,
	// so the callable must outlive the client.  It may be installed after
	// beginChunk(); without one the heartbeat keeps its plain body.
	void setProgressProvider(std::function<PoolProgress()> provider);

	// Terminal reports.  Return false only on transport/parse failure; inspect
	// reply.httpStatus for the lanhub semantics (400/404/409/...).
	bool submitPow(const LanHubChunk& chunk, const std::string& hashedProofKey,
		LanHubReply& reply, std::string& error);
	bool submitWin(long long chunkId, const std::string& privateKey,
		LanHubReply& reply, std::string& error);
	bool releaseChunk(long long chunkId, LanHubReply& reply, std::string& error);
	bool doneChunk(long long chunkId, LanHubReply& reply, std::string& error);

	// Key-found callback plumbing (called from VanitySearch's GPU thread).
	void onKeyFound(const std::string& address, const std::string& privateKey);
	bool hasProofKeys() const;
	bool hasAllProofKeys() const;
	std::size_t proofKeyCount() const;
	std::string buildProofDigest(std::string& error) const;
	std::string proofAddressForHash160(const std::string& hash160Hex) const;

	// Last /api/status snapshot.
	const LanHubStatus& status() const { return status_; }
	std::string targetAddress() const;
	std::string workerId() const { return wireId_; }
	bool authenticated() const { return authMode_; }
	bool solved() const { return solved_.load(); }
	bool terminated() const { return terminated_.load(); }
	bool leaseLost() const { return leaseLost_.load(); }
	bool winReported() const { return winReported_.load(); }
	bool winLost() const { return winLost_.load(); }
	std::string lastDetail() const;
	const PoolConfig& config() const { return cfg_; }
	LanHubCrypto* crypto() { return crypto_; }

private:
	bool normalizeIdentity(std::string& error);
	bool authenticate(std::string& error);
	void startHeartbeat(long long chunkId);
	void stopHeartbeat();
	void heartbeatLoop();
	bool heartbeatOnce(std::string& error, bool withProofs);

	// Performs one request; wraps/decrypts the v2 envelope when authMode_ is on.
	bool apiRequest(const std::string& method, const std::string& url,
		const std::string& jsonBody, long& httpStatus, JsonValue& response,
		std::string& error);
	bool apiGet(const std::string& pathTemplate, JsonValue& response, std::string& error);
	bool apiPost(const std::string& pathTemplate, const std::string& jsonBody,
		long long chunkId, long& httpStatus, JsonValue& response, std::string& error);

	void setDetail(const std::string& detail);
	void applyStopFlags(const JsonValue& doc);

	PoolConfig cfg_;
	Secp256K1* secp_;
	LanHubCrypto* crypto_;

	bool authMode_;
	std::string secretHex_;
	std::string clientPub_;
	std::string hubPub_;
	std::string expectedHubPub_;
	std::string pairKey_;
	std::string wireId_;

	LanHubStatus status_;
	std::string target_;

	// proof task for the current chunk
	std::size_t expectedProofs_;
	std::vector<std::string> proofHash160s_;
	std::map<std::string, std::string> proofAddrToHash_; // synthetic P2PKH -> hash160

	mutable std::mutex foundMutex_;
	std::map<std::string, std::string> foundKeys_; // address -> private key hex

	mutable std::mutex stateMutex_;
	std::string lastDetail_;

	std::atomic<bool> solved_;
	std::atomic<bool> terminated_;
	std::atomic<bool> leaseLost_;
	std::atomic<bool> winReported_;
	std::atomic<bool> winLost_;

	std::thread heartbeatThread_;
	std::atomic<bool> heartbeatRunning_;
	std::atomic<long long> heartbeatChunkId_;
	std::atomic<bool> currentChunkHasTask_;
	int heartbeatSeconds_;
	std::mutex providerMutex_;
	std::function<PoolProgress()> progressProvider_;
};

// Application log (kept here because main.cpp and the client share it).
void logToFile(int gpuIndex, const std::string& msg);

#endif // POOL_CLIENT_H
