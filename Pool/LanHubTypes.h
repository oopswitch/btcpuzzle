// Wire types shared by the lanhub client and main.cpp.

#ifndef LANHUB_TYPES_H
#define LANHUB_TYPES_H

#include <string>
#include <vector>

struct LanHubTask {
	long long taskId;
	std::string xHex; // == chunk current_hex
	std::string yHex; // == chunk end_hex (exclusive)
	std::vector<std::string> proofHash160s;

	LanHubTask() : taskId(0) {}
	bool valid() const { return taskId > 0 && proofHash160s.size() > 0; }
};

struct LanHubChunk {
	long long id;
	std::string currentHex;
	std::string endHex;
	bool hasTask;
	LanHubTask task;

	LanHubChunk() : id(0), hasTask(false) {}
};

struct LanHubClaim {
	int granted;
	bool solved;
	bool terminated;
	std::string code;
	std::string detail;
	std::vector<LanHubChunk> chunks;

	LanHubClaim() : granted(0), solved(false), terminated(false) {}
};

struct LanHubStatus {
	long long puzzleNumber;
	long long totalChunks;
	long long completedChunks;
	bool solved;
	bool powEnabled;
	bool terminated;
	bool checkCompressed;
	bool checkUncompressed;
	std::string target;
	std::string hash160;
	std::string rangeStart;
	std::string rangeEnd;
	std::string code;
	std::string detail;

	LanHubStatus()
		: puzzleNumber(0), totalChunks(0), completedChunks(0), solved(false),
		powEnabled(false), terminated(false), checkCompressed(true),
		checkUncompressed(false) {}
};

struct LanHubReply {
	long httpStatus;
	bool ok;
	bool solved;
	bool terminated;
	std::string code;
	std::string detail;
	long long taskId;
	long long chunkId;
	long long keysScanned;

	LanHubReply()
		: httpStatus(0), ok(false), solved(false), terminated(false),
		taskId(0), chunkId(0), keysScanned(0) {}
};

#endif // LANHUB_TYPES_H
