// End-to-end protocol test for PoolClient against tests/mock_hub.py.
//
// Exercises: init (auth + status), claim, heartbeat, release, pow digest,
// POST /api/pow and POST /api/win -- all through the real v2 envelope.

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "../Pool/LanHubCrypto.h"
#include "../Pool/LanHubJson.h"
#include "../Pool/PoolClient.h"
#include "../SECP256k1.h"

static int failures = 0;

static void check(bool cond, const char* what, const std::string& detail = std::string()) {
	std::printf("%s %s%s%s\n", cond ? "[ ok ]" : "[FAIL]", what,
		detail.empty() ? "" : " -- ", detail.c_str());
	if (!cond) ++failures;
}

static std::string readFile(const std::string& path) {
	std::ifstream in(path.c_str(), std::ios::binary);
	std::ostringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

int main(int argc, char** argv) {
	if (argc < 3) {
		std::printf("usage: test_pool_client <config.toml> <mock_task.json>\n");
		return 2;
	}

	std::string cfgError;
	PoolConfig cfg = PoolConfig::loadFromFile(argv[1], cfgError);
	check(cfgError.empty(), "config loads", cfgError);
	std::string validateError;
	check(cfg.validate(validateError), "config validates", validateError);

	Secp256K1* secp = new Secp256K1();
	secp->Init();

	PoolClient client(cfg, secp);
	std::string error;
	check(client.init(error), "init (auth + status)", error);
	check(client.authenticated(), "client authenticated");

	if (argc >= 4 && std::string(argv[3]) == "--live") {
		const LanHubStatus& st = client.status();
		std::printf("live status: puzzle=%lld target=%s pow=%s solved=%s\n",
			(long long)st.puzzleNumber, st.target.c_str(),
			st.powEnabled ? "yes" : "no", st.solved ? "yes" : "no");
		LanHubClaim probe;
		error.clear();
		bool claimed = client.claim(probe, error);
		std::printf("live claim: ok=%s granted=%d chunks=%d error=%s\n", claimed ? "yes" : "no",
			probe.granted, (int)probe.chunks.size(), error.c_str());
		if (!probe.chunks.empty()) {
			std::printf("  chunk %lld [%s, %s) task=%s\n", (long long)probe.chunks[0].id,
				probe.chunks[0].currentHex.c_str(), probe.chunks[0].endHex.c_str(),
				probe.chunks[0].hasTask ? "yes" : "no");
			LanHubReply rel;
			std::string relError;
			client.releaseChunk(probe.chunks[0].id, rel, relError);
			std::printf("  released: HTTP %ld %s\n", rel.httpStatus, relError.c_str());
		}
		delete secp;
		return claimed ? 0 : 1;
	}

	check(client.status().powEnabled, "hub reports pow enabled");

	LanHubClaim first;
	error.clear();
	check(client.claim(first, error), "first claim", error);
	check(first.granted == 1 && first.chunks.size() == 1, "first claim granted one chunk");
	if (first.chunks.empty()) {
		delete secp;
		return 1;
	}
	check(first.chunks[0].hasTask, "first claim carries a pow task");

	LanHubReply releaseReply;
	error.clear();
	check(client.releaseChunk(first.chunks[0].id, releaseReply, error), "chunk release", error);
	check(releaseReply.httpStatus == 200, "release returns 200");

	LanHubClaim claim;
	error.clear();
	check(client.claim(claim, error), "second claim", error);
	check(claim.granted == 1 && claim.chunks.size() == 1, "second claim granted one chunk");
	if (claim.chunks.empty()) {
		delete secp;
		return 1;
	}
	LanHubChunk chunk = claim.chunks[0];
	check(chunk.hasTask && chunk.task.proofHash160s.size() == 6, "pow task has 6 proofs");

	std::string taskText = readFile(argv[2]);
	JsonValue task;
	std::string jsonError;
	check(JsonValue::parse(taskText, task, jsonError), "mock task file parses", jsonError);
	check(task.intOr("chunk_id") == chunk.id, "task file matches claimed chunk");
	check(task.stringOr("x_hex") == chunk.currentHex, "task x matches window");
	check(task.stringOr("y_hex") == chunk.endHex, "task y matches window");

	client.beginChunk(chunk);
	// Without a provider the heartbeat keeps the plain body (no keys/rate).
	check(client.heartbeatNow(error), "heartbeat without telemetry", error);

	// With a provider every heartbeat carries the scanner telemetry; the mock
	// hub checks the values (run_mock_test.py).
	client.setProgressProvider([]() {
		PoolProgress progress;
		progress.keys = 123456789ULL;
		progress.rate = 3686500000.0; // 3686.5 MK/s
		return progress;
	});
	check(client.heartbeatNow(error), "heartbeat with telemetry", error);

	const JsonValue& proofKeys = task["proof_keys"];
	for (std::size_t i = 0; i < proofKeys.size(); ++i) {
		std::string key = proofKeys[i].stringOr("key");
		std::string h160 = proofKeys[i].stringOr("hash160");
		std::string addr = client.proofAddressForHash160(h160);
		check(!addr.empty(), "proof hash160 maps to P2PKH address", h160);
		client.onKeyFound(addr, key);
	}
	check(client.hasAllProofKeys(), "all proof keys collected");
	check(client.proofKeyCount() == chunk.task.proofHash160s.size(), "proof key count");

	std::string digestError;
	std::string digest = client.buildProofDigest(digestError);
	check(digest == task.stringOr("expected_digest"), "pow digest matches reference", digestError);

	LanHubReply powReply;
	error.clear();
	check(client.submitPow(chunk, digest, powReply, error), "pow submit transport", error);
	check(powReply.httpStatus == 200, "pow accepted", "HTTP " + std::to_string(powReply.httpStatus) +
		" " + powReply.detail);
	check(powReply.keysScanned > 0, "pow reports keys_scanned");

	LanHubReply winReply;
	error.clear();
	check(client.submitWin(chunk.id, "0000000000000000000000000000000000000000000000000000000000000001",
		winReply, error), "win submit transport", error);
	check(winReply.httpStatus == 200, "win accepted", "HTTP " + std::to_string(winReply.httpStatus));
	client.endChunk();

	delete secp;
	if (failures == 0) {
		std::printf("\nall protocol checks passed\n");
		return 0;
	}
	std::printf("\n%d protocol check(s) failed\n", failures);
	return 1;
}
