#include "PoolClient.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>

#include "LanHubCrypto.h"
#include "LanHubHttp.h"
#include "Logger.h"

std::mutex logMutex;

void logToFile(int gpuIndex, const std::string& msg) {
	std::lock_guard<std::mutex> lock(logMutex);
	std::ofstream f("poolclient.log", std::ios::app);
	if (!f.is_open()) return;
	std::time_t now = std::time(NULL);
	char buf[32];
#ifdef _WIN32
	struct tm tmv;
	localtime_s(&tmv, &now);
	std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
#else
	std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
#endif
	f << "[" << buf << "][GPU" << gpuIndex << "] " << msg << "\n";
}

namespace {

std::string trimCopy(const std::string& s) {
	std::size_t a = s.find_first_not_of(" \t\r\n");
	if (a == std::string::npos) return std::string();
	std::size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr(a, b - a + 1);
}

std::string lowerCopy(const std::string& s) {
	std::string out = s;
	for (std::size_t i = 0; i < out.size(); ++i) {
		if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] - 'A' + 'a');
	}
	return out;
}

bool isHexString(const std::string& s, std::size_t exactBytes = 0) {
	if (s.size() % 2 != 0) return false;
	if (exactBytes != 0 && s.size() != exactBytes * 2) return false;
	for (std::size_t i = 0; i < s.size(); ++i) {
		char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
	}
	return true;
}

std::string normalizeKeyHex(const std::string& in) {
	std::string s = trimCopy(in);
	if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s = s.substr(2);
	s = lowerCopy(s);
	if (s.size() < 64) s = std::string(64 - s.size(), '0') + s;
	return s;
}

std::string detailText(const JsonValue& doc) {
	if (!doc.isObject()) return std::string();
	const JsonValue& d = doc["detail"];
	if (d.isString()) return d.asString();
	if (d.isArray()) {
		std::string out;
		for (std::size_t i = 0; i < d.size(); ++i) {
			const JsonValue& item = d[i];
			if (item.isObject()) {
				std::string msg = item.stringOr("msg");
				if (msg.empty() && item.has("detail")) msg = item["detail"].asString();
				if (!msg.empty()) {
					if (!out.empty()) out += "; ";
					out += msg;
				}
			}
		}
		if (!out.empty()) return out;
		return "request validation failed";
	}
	return std::string();
}

std::string detailOr(const JsonValue& doc, const std::string& fallback) {
	std::string d = detailText(doc);
	return d.empty() ? fallback : d;
}

std::string shortHex(const std::string& s) {
	if (s.size() <= 16) return s;
	return s.substr(0, 8) + "..." + s.substr(s.size() - 8);
}

bool fileExists(const std::string& path) {
	FILE* f = std::fopen(path.c_str(), "rb");
	if (!f) return false;
	std::fclose(f);
	return true;
}

bool readWholeFile(const std::string& path, std::string& out) {
	std::ifstream in(path.c_str(), std::ios::binary);
	if (!in.is_open()) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

} // namespace

PoolClient::PoolClient(const PoolConfig& cfg, Secp256K1* secp)
	: cfg_(cfg), secp_(secp), crypto_(NULL), authMode_(false), expectedProofs_(0),
	solved_(false), terminated_(false), leaseLost_(false), winReported_(false),
	winLost_(false), heartbeatRunning_(false), heartbeatChunkId_(0),
	currentChunkHasTask_(false), heartbeatSeconds_(cfg.heartbeatSeconds) {
	crypto_ = new LanHubCrypto(secp_);
	if (heartbeatSeconds_ < 5) heartbeatSeconds_ = 30;
	if (heartbeatSeconds_ > 600) heartbeatSeconds_ = 600;
}

PoolClient::~PoolClient() {
	stopHeartbeat();
	delete crypto_;
	crypto_ = NULL;
}

bool PoolClient::init(std::string& error) {
	if (secp_ == NULL) {
		error = "secp256k1 context is null";
		return false;
	}
	if (!normalizeIdentity(error)) return false;

	if (authMode_ || !secretHex_.empty()) {
		if (!authenticate(error)) return false;
	}

	LanHubStatus st;
	if (!fetchStatus(st, error)) return false;

	if (st.puzzleNumber > 0 && cfg_.targetPuzzle > 0 && st.puzzleNumber != cfg_.targetPuzzle) {
		logMessage(WARNING, ("[lanhub] hub is serving puzzle " + std::to_string(st.puzzleNumber) +
			", config says " + std::to_string(cfg_.targetPuzzle) + " (using the hub's value)").c_str());
	}
	if (cfg_.targetPuzzle <= 0) cfg_.targetPuzzle = (int)st.puzzleNumber;

	if (st.target.empty()) {
		error = "/api/status did not return a target address";
		return false;
	}
	target_ = st.target;

	if (!authMode_) {
		logMessage(WARNING, "[lanhub] no client identity configured: running the anonymous nickname track.");
		logMessage(WARNING, "[lanhub] pow is only available on the auth track; this run will use done().");
	} else if (!cfg_.powOptIn) {
		logMessage(WARNING, "[lanhub] pow disabled by config ([remote] pow=false); this run will use done().");
	} else if (!st.powEnabled) {
		logMessage(WARNING, "[lanhub] hub pow emergency gate is off (pow_enabled=false); "
			"pow claims will degrade to done().");
	} else {
		logMessage(INFO, "[lanhub] pow opt-in enabled: claims request pow=true.");
	}

	std::cout << "========================================" << std::endl;
	std::cout << "Client               => lanhub pool client " << POOL_VERSION << std::endl;
	std::cout << "Hub                  => " << cfg_.remoteUri << std::endl;
	std::cout << "Worker               => " << cfg_.workerName << std::endl;
	std::cout << "Worker ID            => " << (authMode_ ? shortHex(wireId_) : wireId_) << std::endl;
	if (authMode_) {
		std::cout << "Client npub          => " << LanHubCrypto::npubEncode(clientPub_) << std::endl;
		std::cout << "Hub npub             => " << LanHubCrypto::npubEncode(hubPub_) << std::endl;
	}
	std::cout << "Puzzle               => " << st.puzzleNumber << std::endl;
	std::cout << "Target               => " << st.target << std::endl;
	std::cout << "PoW                  => " << (st.powEnabled ? "enabled" : "disabled") << std::endl;
	std::cout << "Capability           => " << cfg_.capability << " keys/claim" << std::endl;
	std::cout << "========================================" << std::endl;
	logToFile(cfg_.gpuIndex, "lanhub client init: hub=" + cfg_.remoteUri +
		" worker=" + cfg_.workerName + " auth=" + (authMode_ ? "yes" : "no") +
		" puzzle=" + std::to_string(st.puzzleNumber));
	return true;
}

bool PoolClient::normalizeIdentity(std::string& error) {
	// Start from a clean slate so a reconnect after the identity file was
	// removed/changed cannot silently reuse stale keys or a stale wire id.
	secretHex_.clear();
	clientPub_.clear();
	wireId_.clear();
	expectedHubPub_.clear();
	authMode_ = false;

	if (!cfg_.hubNpubSha256.empty() && !isHexString(trimCopy(cfg_.hubNpubSha256), 32)) {
		error = "[identity] hub_npub_sha256 must be 64 hex characters";
		return false;
	}

	std::string secretInput = cfg_.secretInput;
	std::string pubInput = cfg_.clientPubkeyInput;

	// lanhub convention: an identity.json next to the config means "auth track".
	// Inline [identity] keys (nsec/npub) take precedence over the file.
	if (secretInput.empty() && pubInput.empty() && !cfg_.identityFile.empty() &&
		fileExists(cfg_.identityFile)) {
		std::string text;
		if (!readWholeFile(cfg_.identityFile, text)) {
			error = "cannot read identity file: " + cfg_.identityFile;
			return false;
		}
		JsonValue identity;
		std::string jsonError;
		if (!JsonValue::parse(text, identity, jsonError)) {
			error = "identity file is not valid JSON (" + cfg_.identityFile + "): " + jsonError;
			return false;
		}
		secretInput = identity.stringOr("secret_key");
		if (secretInput.empty()) secretInput = identity.stringOr("nsec");
		pubInput = identity.stringOr("pubkey");
		if (pubInput.empty()) pubInput = identity.stringOr("npub");
		if (secretInput.empty()) {
			error = "identity file exists but has no secret_key/nsec: " + cfg_.identityFile;
			return false;
		}
		logToFile(cfg_.gpuIndex, "identity loaded from " + cfg_.identityFile);
	}

	if (!cfg_.hubPubkeyInput.empty()) {
		if (!LanHubCrypto::normalizePubkey(cfg_.hubPubkeyInput, expectedHubPub_, error)) {
			error = "invalid hub public key: " + error;
			return false;
		}
	}

	if (secretInput.empty()) {
		if (!pubInput.empty()) {
			error = "[identity] a client public key is configured but the private key is missing "
				"(set nsec / secret_key); without it auth and pow are impossible";
			return false;
		}
		authMode_ = false;
		wireId_ = cfg_.workerName;
		if (wireId_.size() > 64) wireId_ = wireId_.substr(0, 64);
		if (wireId_.empty()) wireId_ = "worker";
		return true;
	}

	if (!LanHubCrypto::decodeSecret(secretInput, secretHex_, error)) {
		error = "invalid client private key: " + error;
		return false;
	}

	std::string derived = LanHubCrypto::pubkeyFromSecret(secp_, secretHex_);
	if (derived.empty()) {
		error = "client private key is not a valid secp256k1 scalar";
		return false;
	}

	if (!pubInput.empty()) {
		std::string configured;
		if (!LanHubCrypto::normalizePubkey(pubInput, configured, error)) {
			error = "invalid client public key: " + error;
			return false;
		}
		if (configured != derived) {
			error = "identity is inconsistent: the configured npub/pubkey does not match the key derived from nsec";
			return false;
		}
	}

	clientPub_ = derived;
	wireId_ = clientPub_;
	return true;
}

bool PoolClient::authenticate(std::string& error) {
	if (secretHex_.empty() || clientPub_.empty()) {
		error = "cannot authenticate without an identity key";
		return false;
	}

	// /api/auth is the one plaintext POST.  Make sure a retry after a previous
	// successful auth (e.g. status fetch failed) does not wrap it in the v2
	// envelope.
	authMode_ = false;
	pairKey_.clear();

	std::string name = cfg_.workerName;
	if (name.size() > 128) name = name.substr(0, 128);

	std::ostringstream body;
	body << "{\"pubkey\":" << jsonQuote(clientPub_)
		<< ",\"name\":" << jsonQuote(name)
		<< ",\"capability\":" << (unsigned long long)cfg_.capability
		<< ",\"version\":1}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.authPath, body.str(), 0, httpStatus, doc, error)) return false;
	if (httpStatus != 200) {
		error = "auth rejected (HTTP " + std::to_string(httpStatus) + "): " + detailOr(doc, "no detail");
		return false;
	}

	const JsonValue& env = doc["auth"];
	if (!env.isObject()) {
		error = "/api/auth response has no auth envelope";
		return false;
	}
	if (env.intOr("v", 0) != 1) {
		error = "unsupported auth envelope version";
		return false;
	}

	std::string plaintext;
	if (!crypto_->decryptAuth(secretHex_, clientPub_,
		env.stringOr("ephemeral_pubkey"), env.stringOr("nonce"),
		env.stringOr("ciphertext"), plaintext, error)) {
		error = "cannot decrypt the auth envelope: " + error;
		return false;
	}

	JsonValue payload;
	std::string jsonError;
	if (!JsonValue::parse(plaintext, payload, jsonError)) {
		error = "auth envelope payload is not valid JSON: " + jsonError;
		return false;
	}

	std::string hubPub;
	if (!LanHubCrypto::normalizePubkey(payload.stringOr("hub_pubkey"), hubPub, error)) {
		error = "auth envelope has no valid hub_pubkey: " + error;
		return false;
	}

	if (!expectedHubPub_.empty() && expectedHubPub_ != hubPub) {
		error = "hub identity mismatch: the hub proved key " + shortHex(hubPub) +
			" but config pins " + shortHex(expectedHubPub_);
		return false;
	}

	if (!cfg_.hubNpubSha256.empty()) {
		std::string npub = LanHubCrypto::npubEncode(hubPub);
		std::string digest = LanHubCrypto::sha256Hex(npub);
		if (digest != lowerCopy(trimCopy(cfg_.hubNpubSha256))) {
			error = "hub identity mismatch: npub_sha256 does not match the configured pin";
			return false;
		}
	}

	hubPub_ = hubPub;
	if (!LanHubCrypto::staticKey(secp_, secretHex_, hubPub_, pairKey_, error)) {
		error = "cannot derive the v2 static channel key: " + error;
		return false;
	}

	authMode_ = true;
	wireId_ = clientPub_;
	if (expectedHubPub_.empty()) {
		logMessage(WARNING, "[lanhub] no hub_npub/hub_pubkey pin in config: trusting the key "
			"learned from auth (TOFU); add it to config.toml to pin the hub.");
	}
	logMessage(SUCCESS, ("[lanhub] authenticated, hub npub " + LanHubCrypto::npubEncode(hubPub_)).c_str());
	logToFile(cfg_.gpuIndex, "lanhub auth ok: hub_pubkey=" + hubPub_);
	return true;
}

bool PoolClient::reconnect(std::string& error) {
	stopHeartbeat();
	authMode_ = false;
	hubPub_.clear();
	pairKey_.clear();

	if (!normalizeIdentity(error)) return false;
	if (!secretHex_.empty() && !authenticate(error)) return false;
	return fetchStatus(status_, error);
}

bool PoolClient::apiRequest(const std::string& method, const std::string& url,
	const std::string& jsonBody, long& httpStatus, JsonValue& response,
	std::string& error) {
	std::string body = jsonBody;

	if (method == "POST" && authMode_) {
		std::string nonce;
		std::string ciphertext;
		if (!LanHubCrypto::encryptStatic(pairKey_, clientPub_, jsonBody, nonce, ciphertext, error)) {
			error = "v2 envelope encryption failed: " + error;
			return false;
		}
		std::ostringstream outer;
		outer << "{\"pubkey\":" << jsonQuote(clientPub_)
			<< ",\"enc\":{\"v\":2,\"nonce\":" << jsonQuote(nonce)
			<< ",\"ciphertext\":" << jsonQuote(ciphertext) << "}}";
		body = outer.str();
	}

	HttpResult http = LanHubHttp::request(method, url, body, 15000);
	if (!http.transportOk) {
		error = "transport error for " + url + ": " + http.error;
		return false;
	}
	httpStatus = http.status;
	response = JsonValue();
	std::string jsonError;

	if (!http.body.empty()) {
		if (!JsonValue::parse(http.body, response, jsonError)) {
			error = "invalid JSON from " + url + " (HTTP " + std::to_string(http.status) + "): " + jsonError;
			return false;
		}
	}

	// Business responses are sealed with the v2 static channel once auth is on.
	if (authMode_ && response.isObject() && response.has("enc")) {
		const JsonValue& env = response["enc"];
		if (env.intOr("v", 0) != 2) {
			error = "unsupported response envelope version";
			return false;
		}
		std::string plaintext;
		if (!LanHubCrypto::decryptStatic(pairKey_, hubPub_,
			env.stringOr("nonce"), env.stringOr("ciphertext"), plaintext, error)) {
			error = "cannot decrypt the hub response envelope: " + error;
			return false;
		}
		JsonValue inner;
		if (!JsonValue::parse(plaintext, inner, jsonError)) {
			error = "decrypted response is not valid JSON: " + jsonError;
			return false;
		}
		response = inner;
	}

	return true;
}

bool PoolClient::apiGet(const std::string& pathTemplate, JsonValue& response, std::string& error) {
	long httpStatus = 0;
	if (!apiRequest("GET", cfg_.urlFor(pathTemplate), std::string(), httpStatus, response, error)) {
		return false;
	}
	if (httpStatus != 200) {
		error = "HTTP " + std::to_string(httpStatus) + ": " + detailOr(response, "empty response");
		return false;
	}
	return true;
}

bool PoolClient::apiPost(const std::string& pathTemplate, const std::string& jsonBody,
	long long chunkId, long& httpStatus, JsonValue& response, std::string& error) {
	return apiRequest("POST", cfg_.urlFor(pathTemplate, chunkId), jsonBody, httpStatus, response, error);
}

bool PoolClient::fetchStatus(LanHubStatus& out, std::string& error) {
	JsonValue doc;
	if (!apiGet(cfg_.statusPath, doc, error)) return false;

	const JsonValue& meta = doc["meta"];
	if (!meta.isObject()) {
		error = "/api/status response has no meta object";
		return false;
	}

	LanHubStatus st;
	st.puzzleNumber = meta.intOr("puzzle_number", 0);
	st.totalChunks = meta.intOr("total_chunks", 0);
	st.completedChunks = meta.intOr("completed_chunks", 0);
	st.target = meta.stringOr("target");
	st.hash160 = meta.stringOr("hash160");
	st.rangeStart = meta.stringOr("range_start");
	st.rangeEnd = meta.stringOr("range_end");
	st.solved = meta.boolOr("solved", false);
	st.checkCompressed = meta.boolOr("check_compressed_pk", true);
	st.checkUncompressed = meta.boolOr("check_uncompressed_pk", false);
	st.powEnabled = doc.boolOr("pow_enabled", true);
	st.terminated = doc.boolOr("terminated", false);
	st.code = doc.stringOr("code");
	st.detail = doc.stringOr("detail");

	if (meta.has("hash160")) {
		const JsonValue& h = meta["hash160"];
		if (h.isString() && !h.asString().empty()) st.hash160 = h.asString();
	}

	status_ = st;
	out = st;
	if (st.solved) solved_.store(true);
	if (st.terminated) terminated_.store(true);
	if (!st.detail.empty()) setDetail(st.detail);
	return true;
}

bool PoolClient::claim(LanHubClaim& claim, std::string& error) {
	claim = LanHubClaim();

	std::ostringstream body;
	body << "{\"worker_id\":" << jsonQuote(wireId_)
		<< ",\"count\":1"
		<< ",\"capability\":" << (unsigned long long)cfg_.capability;
	// Phase 2 is per-claim opt-in: the hub only attaches a pow task when the
	// client asks for it, and only for registered pubkeys (anonymous + pow
	// would be rejected with 400, so anonymous claims never ask).
	if (authMode_ && cfg_.powOptIn) body << ",\"pow\":true";
	body << "}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.claimPath, body.str(), 0, httpStatus, doc, error)) return false;

	claim.solved = doc.boolOr("solved", false);
	claim.terminated = doc.boolOr("terminated", false);
	claim.code = doc.stringOr("code");
	claim.detail = doc.stringOr("detail");

	const JsonValue& chunks = doc["chunks"];
	if (chunks.isArray()) {
		for (std::size_t i = 0; i < chunks.size(); ++i) {
			const JsonValue& item = chunks[i];
			if (!item.isObject()) continue;
			LanHubChunk chunk;
			chunk.id = item.intOr("id", 0);
			chunk.currentHex = lowerCopy(item.stringOr("current_hex"));
			chunk.endHex = lowerCopy(item.stringOr("end_hex"));
			const JsonValue& task = item["task"];
			if (task.isObject()) {
				chunk.hasTask = true;
				chunk.task.taskId = task.intOr("task_id", 0);
				chunk.task.xHex = lowerCopy(task.stringOr("x_hex"));
				chunk.task.yHex = lowerCopy(task.stringOr("y_hex"));
				const JsonValue& proofs = task["proof_hash160s"];
				if (proofs.isArray()) {
					for (std::size_t j = 0; j < proofs.size(); ++j) {
						if (proofs[j].isString()) chunk.task.proofHash160s.push_back(lowerCopy(proofs[j].asString()));
					}
				}
				if (!chunk.task.valid()) {
					logToFile(cfg_.gpuIndex, "claim: ignoring malformed pow task on chunk " +
						std::to_string(chunk.id));
					chunk.hasTask = false;
				}
			}
			claim.chunks.push_back(chunk);
		}
	}

	claim.granted = (int)doc.intOr("granted", (long long)claim.chunks.size());
	applyStopFlags(doc);

	if (httpStatus != 200) {
		error = "claim failed (HTTP " + std::to_string(httpStatus) + "): " + detailOr(doc, "no detail");
		return true;
	}

	if (claim.granted > 0 && claim.chunks.empty()) {
		error = "claim says granted=" + std::to_string(claim.granted) + " but chunks[] is empty";
	}

	return true;
}

void PoolClient::beginChunk(const LanHubChunk& chunk) {
	stopHeartbeat();

	{
		std::lock_guard<std::mutex> lock(foundMutex_);
		foundKeys_.clear();
		proofAddrToHash_.clear();
		proofHash160s_.clear();

		if (chunk.hasTask) {
			proofHash160s_ = chunk.task.proofHash160s;
			for (std::size_t i = 0; i < proofHash160s_.size(); ++i) {
				const std::string& h = proofHash160s_[i];
				std::string addr = LanHubCrypto::p2pkhFromHash160(h);
				if (!addr.empty()) proofAddrToHash_[addr] = h;
			}
		}
		expectedProofs_ = proofHash160s_.size();
	}

	leaseLost_.store(false);
	winLost_.store(false);
	winReported_.store(false);

	heartbeatChunkId_.store(chunk.id);
	currentChunkHasTask_.store(chunk.hasTask);
	heartbeatRunning_.store(true);
	heartbeatThread_ = std::thread(&PoolClient::heartbeatLoop, this);

	logToFile(cfg_.gpuIndex, "chunk " + std::to_string(chunk.id) + " begin: window=[" +
		chunk.currentHex + ", " + chunk.endHex + ") pow=" + (chunk.hasTask ? "yes" : "no") +
		" proofs=" + std::to_string(expectedProofs_));
}

void PoolClient::endChunk() {
	stopHeartbeat();
	currentChunkHasTask_.store(false);
}

void PoolClient::startHeartbeat(long long chunkId) {
	heartbeatChunkId_.store(chunkId);
	if (heartbeatRunning_.load()) return;
	heartbeatRunning_.store(true);
	heartbeatThread_ = std::thread(&PoolClient::heartbeatLoop, this);
}

void PoolClient::stopHeartbeat() {
	if (!heartbeatRunning_.exchange(false)) {
		if (heartbeatThread_.joinable()) heartbeatThread_.join();
		return;
	}
	if (heartbeatThread_.joinable()) heartbeatThread_.join();
}

void PoolClient::heartbeatLoop() {
	int elapsed = 0;
	while (heartbeatRunning_.load()) {
		for (int i = 0; i < 10 && heartbeatRunning_.load(); ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		elapsed++;
		if (!heartbeatRunning_.load()) break;
		// heartbeatSeconds_ ticks of 1s each
		if (elapsed < heartbeatSeconds_) continue;
		elapsed = 0;

		std::string error;
		if (!heartbeatOnce(error, currentChunkHasTask_.load())) {
			logToFile(cfg_.gpuIndex, "heartbeat failed: " + error);
		}
		if (leaseLost_.load() || solved_.load() || terminated_.load()) {
			// Keep the thread alive but idle; endChunk() joins it.
			heartbeatRunning_.store(false);
		}
	}
}

bool PoolClient::heartbeatNow(std::string& error) {
	return heartbeatOnce(error, currentChunkHasTask_.load());
}

void PoolClient::setProgressProvider(std::function<PoolProgress()> provider) {
	std::lock_guard<std::mutex> lock(providerMutex_);
	progressProvider_ = provider;
}

bool PoolClient::heartbeatOnce(std::string& error, bool withProofs) {
	long long chunkId = heartbeatChunkId_.load();
	if (chunkId <= 0) return true;

	std::ostringstream body;
	body << "{\"worker_id\":" << jsonQuote(wireId_);
	if (withProofs) {
		// UI-only progress: hub caches this per chunk and exposes it as
		// status chunks[].pow.done.  It is not verified and grants no credit.
		body << ",\"proofs_done\":" << (long long)proofKeyCount();
	}
	// Transient telemetry (lanhub §6): process-cumulative keys and the current
	// scan rate, i.e. the same keys/s the terminal prints.  Only sent when the
	// embedder wired a provider (the protocol test and older embedders do not).
	std::function<PoolProgress()> provider;
	{
		std::lock_guard<std::mutex> lock(providerMutex_);
		provider = progressProvider_;
	}
	if (provider) {
		PoolProgress progress = provider();
		if (!(progress.rate >= 0.0)) progress.rate = 0.0; // also catches NaN
		char rateText[32];
		std::snprintf(rateText, sizeof(rateText), "%.1f", progress.rate);
		body << ",\"keys\":" << progress.keys << ",\"rate\":" << rateText;
	}
	body << "}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.heartbeatPath, body.str(), chunkId, httpStatus, doc, error)) return false;

	if (httpStatus == 404 || httpStatus == 409) {
		leaseLost_.store(true);
		setDetail(detailOr(doc, "lease lost"));
		logToFile(cfg_.gpuIndex, "chunk " + std::to_string(chunkId) +
			" heartbeat: lease lost (HTTP " + std::to_string(httpStatus) + ")");
		return true;
	}
	if (httpStatus != 200) {
		error = "heartbeat HTTP " + std::to_string(httpStatus) + ": " + detailOr(doc, "no detail");
		return false;
	}
	applyStopFlags(doc);
	return true;
}

bool PoolClient::submitPow(const LanHubChunk& chunk, const std::string& hashedProofKey,
	LanHubReply& reply, std::string& error) {
	reply = LanHubReply();
	if (!chunk.hasTask) {
		error = "chunk has no pow task";
		return false;
	}

	std::ostringstream body;
	body << "{\"worker_id\":" << jsonQuote(wireId_)
		<< ",\"task_id\":" << chunk.task.taskId
		<< ",\"chunk_id\":" << chunk.id
		<< ",\"hashed_proof_key\":" << jsonQuote(lowerCopy(hashedProofKey)) << "}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.powPath, body.str(), 0, httpStatus, doc, error)) return false;

	reply.httpStatus = httpStatus;
	reply.ok = (httpStatus == 200 && doc.boolOr("ok", true));
	reply.solved = doc.boolOr("solved", false);
	reply.terminated = doc.boolOr("terminated", false);
	reply.code = doc.stringOr("code");
	reply.taskId = doc.intOr("task_id", chunk.task.taskId);
	reply.chunkId = doc.intOr("chunk_id", chunk.id);
	reply.keysScanned = doc.intOr("keys_scanned", 0);
	reply.detail = detailText(doc);

	if (httpStatus == 404 || httpStatus == 409) leaseLost_.store(true);
	applyStopFlags(doc);
	setDetail(reply.detail);
	return true;
}

bool PoolClient::submitWin(long long chunkId, const std::string& privateKey,
	LanHubReply& reply, std::string& error) {
	reply = LanHubReply();

	std::ostringstream body;
	body << "{\"worker_id\":" << jsonQuote(wireId_)
		<< ",\"chunk_id\":" << chunkId;
	if (authMode_) {
		body << ",\"private_key\":" << jsonQuote(privateKey);
	}
	body << "}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.winPath, body.str(), 0, httpStatus, doc, error)) return false;

	// The lease may have been reclaimed while the scan was running.  lanhub has
	// an external-win path for exactly this case: omit chunk_id, supply the
	// private key, and the hub locates the chunk itself.  Retrying there means a
	// genuinely found key still reaches the hub (and its sweep watchdog).
	if ((httpStatus == 404 || httpStatus == 409) && authMode_) {
		std::ostringstream external;
		external << "{\"worker_id\":" << jsonQuote(wireId_)
			<< ",\"private_key\":" << jsonQuote(privateKey) << "}";
		long retryStatus = 0;
		JsonValue retryDoc;
		std::string retryError;
		if (apiPost(cfg_.winPath, external.str(), 0, retryStatus, retryDoc, retryError)) {
			httpStatus = retryStatus;
			doc = retryDoc;
			error.clear();
		} else {
			logToFile(cfg_.gpuIndex, "external win retry failed: " + retryError);
		}
	}

	reply.httpStatus = httpStatus;
	reply.ok = (httpStatus == 200 && doc.boolOr("ok", true));
	reply.solved = doc.boolOr("solved", false);
	reply.terminated = doc.boolOr("terminated", false);
	reply.detail = detailText(doc);

	if (httpStatus == 200) {
		winReported_.store(true);
		solved_.store(true);
	} else if (httpStatus == 409) {
		// Somebody else solved first; the key was still handed to the hub.
		winLost_.store(true);
		solved_.store(true);
	} else if (httpStatus == 404) {
		winLost_.store(true);
		leaseLost_.store(true);
	}
	setDetail(reply.detail);
	return true;
}

bool PoolClient::releaseChunk(long long chunkId, LanHubReply& reply, std::string& error) {
	reply = LanHubReply();
	std::ostringstream body;
	body << "{\"worker_id\":" << jsonQuote(wireId_) << "}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.releasePath, body.str(), chunkId, httpStatus, doc, error)) return false;

	reply.httpStatus = httpStatus;
	reply.ok = (httpStatus == 200);
	reply.detail = detailText(doc);
	if (httpStatus == 404 || httpStatus == 409) leaseLost_.store(true);
	setDetail(reply.detail);
	return true;
}

bool PoolClient::doneChunk(long long chunkId, LanHubReply& reply, std::string& error) {
	reply = LanHubReply();
	std::ostringstream body;
	body << "{\"worker_id\":" << jsonQuote(wireId_) << "}";

	long httpStatus = 0;
	JsonValue doc;
	if (!apiPost(cfg_.donePath, body.str(), chunkId, httpStatus, doc, error)) return false;

	reply.httpStatus = httpStatus;
	reply.ok = (httpStatus == 200);
	reply.detail = detailText(doc);
	if (httpStatus == 404 || httpStatus == 409) leaseLost_.store(true);
	setDetail(reply.detail);
	return true;
}

void PoolClient::onKeyFound(const std::string& address, const std::string& privateKey) {
	std::string key = normalizeKeyHex(privateKey);
	if (!isHexString(key, 32)) {
		logToFile(cfg_.gpuIndex, "key-found callback: invalid private key for address " + address);
		return;
	}

	// Only a *new* proof hit triggers the immediate progress heartbeat; the GPU
	// can report the same address more than once (endomorphism/symmetry paths).
	bool newProof = false;
	std::string proofHash;
	{
		std::lock_guard<std::mutex> lock(foundMutex_);
		bool existed = foundKeys_.find(address) != foundKeys_.end();
		foundKeys_[address] = key;
		if (!existed) {
			std::map<std::string, std::string>::const_iterator it = proofAddrToHash_.find(address);
			if (it != proofAddrToHash_.end()) {
				newProof = true;
				proofHash = it->second;
			}
		}
	}
	if (!newProof) return;

	logToFile(cfg_.gpuIndex, "pow proof key found: hash160=" + proofHash);
	std::string heartbeatError;
	if (!heartbeatOnce(heartbeatError, true)) {
		logToFile(cfg_.gpuIndex, "pow proof heartbeat failed: " + heartbeatError);
	}
}

bool PoolClient::hasProofKeys() const {
	return proofKeyCount() > 0;
}

std::size_t PoolClient::proofKeyCount() const {
	std::lock_guard<std::mutex> lock(foundMutex_);
	std::size_t n = 0;
	for (std::size_t i = 0; i < proofHash160s_.size(); ++i) {
		std::string addr = LanHubCrypto::p2pkhFromHash160(proofHash160s_[i]);
		if (foundKeys_.find(addr) != foundKeys_.end()) ++n;
	}
	return n;
}

bool PoolClient::hasAllProofKeys() const {
	if (expectedProofs_ == 0) return false;
	return proofKeyCount() == expectedProofs_;
}

std::string PoolClient::buildProofDigest(std::string& error) const {
	std::lock_guard<std::mutex> lock(foundMutex_);
	if (expectedProofs_ == 0) {
		error = "no pow proof targets for this chunk";
		return std::string();
	}

	std::vector<std::string> keys;
	for (std::size_t i = 0; i < proofHash160s_.size(); ++i) {
		std::string addr = LanHubCrypto::p2pkhFromHash160(proofHash160s_[i]);
		std::map<std::string, std::string>::const_iterator it = foundKeys_.find(addr);
		if (it == foundKeys_.end()) {
			error = "missing pow proof key for hash160 " + proofHash160s_[i];
			return std::string();
		}
		keys.push_back(lowerCopy(it->second));
	}

	// Digest input = ascending 32-byte big-endian keys, concatenated.  The keys
	// are fixed-width lowercase hex, so lexicographic order == numeric order.
	std::sort(keys.begin(), keys.end());
	std::string raw;
	raw.reserve(keys.size() * 32);
	for (std::size_t i = 0; i < keys.size(); ++i) {
		if (!isHexString(keys[i], 32)) {
			error = "invalid proof key hex";
			return std::string();
		}
		std::string bytes;
		std::string hexError;
		if (!LanHubCrypto::fromHex(keys[i], bytes, hexError)) {
			error = hexError;
			return std::string();
		}
		raw += bytes;
	}
	return LanHubCrypto::sha256Hex(raw);
}

std::string PoolClient::proofAddressForHash160(const std::string& hash160Hex) const {
	return LanHubCrypto::p2pkhFromHash160(hash160Hex);
}

std::string PoolClient::targetAddress() const {
	return target_;
}

std::string PoolClient::lastDetail() const {
	std::lock_guard<std::mutex> lock(stateMutex_);
	return lastDetail_;
}

void PoolClient::setDetail(const std::string& detail) {
	if (detail.empty()) return;
	std::lock_guard<std::mutex> lock(stateMutex_);
	lastDetail_ = detail;
}

void PoolClient::applyStopFlags(const JsonValue& doc) {
	if (doc.boolOr("terminated", false)) terminated_.store(true);
	if (doc.boolOr("solved", false)) solved_.store(true);
	std::string detail = doc.stringOr("detail");
	if (!detail.empty()) setDetail(detail);
}
