/*
 * This file is part of the VanitySearch distribution (https://github.com/JeanLucPons/VanitySearch).
 * Copyright (c) 2019 Jean Luc PONS.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "Timer.h"
#include "Vanity.h"
#include "SECP256k1.h"
#include "Base58.h"
#include "Bech32.h"
#include <fstream>
#include <string>
#include <string.h>
#include <stdexcept>
#include "hash/sha512.h"
#include "hash/sha256.h"
#include "Pool/PoolConfig.h"
#include "Pool/PoolClient.h"
#include "Pool/LanHubCrypto.h"
#include <iostream>
#include <atomic>
#include <cstdint>
#include <thread>
#include <chrono>
#include <regex>
#include <mutex>
#include <map>
#include <cstdlib>
#include <cstdio>
#include <csignal>
#include "Pool/Logger.h"

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif


class VanitySearch;

#define RELEASE "2.0 lanhub pool client"

using namespace std;

// ---------------------------------------------------------------------------
// Ctrl+C / shutdown
//
// The lease of the chunk being scanned is only given back by
// done()/release()/win(); an abrupt exit therefore leaves the window leased
// until the hub's TTL expires and, on the pow track, keeps its task active.
// The handler below only raises a flag: the scan loop stops the GPU threads,
// releases the chunk and exits.  A second Ctrl+C exits immediately.
// ---------------------------------------------------------------------------

namespace {

const int EXIT_INTERRUPTED = 130;

std::atomic<bool> gShutdownRequested(false);
std::atomic<VanitySearch*> gActiveSearch(NULL);
// Guards the live-scan telemetry: the heartbeat thread reads the active
// VanitySearch while the scan runs, the main thread retires it (and folds its
// key count into the cumulative total) when the window is done.
std::mutex gSearchTelemetryMutex;

bool shutdownRequested() {
	return gShutdownRequested.load();
}

// Sleeps in short slices and gives up early when Ctrl+C arrives, so the retry
// and backoff paths do not delay the release by seconds.
bool sleepUnlessShutdown(int totalMs) {
	for (int waited = 0; waited < totalMs; waited += 100) {
		if (shutdownRequested()) return false;
		int slice = (totalMs - waited < 100) ? (totalMs - waited) : 100;
		std::this_thread::sleep_for(std::chrono::milliseconds(slice));
	}
	return !shutdownRequested();
}

void noteShutdown(const char* how) {
	if (gShutdownRequested.exchange(true)) {
		// Second Ctrl+C: do not wait for the release round-trip.
		std::_Exit(EXIT_INTERRUPTED);
	}
	if (VanitySearch* v = gActiveSearch.load()) v->requestStop();
	logMessage(WARNING, (std::string("[lanhub] ") + how + ": stopping the scan and releasing "
		"the current chunk (Ctrl+C again to quit immediately)").c_str());
}

#ifdef _WIN32
BOOL WINAPI consoleCtrlHandler(DWORD type) {
	if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
		noteShutdown(type == CTRL_C_EVENT ? "Ctrl+C" : "Ctrl+Break");
		return TRUE;
	}
	return FALSE;
}
#else
// Signal context: atomics only, no logging.
extern "C" void posixInterruptHandler(int sig) {
	(void)sig;
	if (gShutdownRequested.exchange(true)) std::_Exit(EXIT_INTERRUPTED);
	if (VanitySearch* v = gActiveSearch.load()) v->requestStop();
}
#endif

void installShutdownHandlers() {
#ifdef _WIN32
	SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
#else
	std::signal(SIGINT, posixInterruptHandler);
	std::signal(SIGTERM, posixInterruptHandler);
#endif
}

} // namespace

#ifdef WITH_GPU
if (gpuId.size() > 0) {
	// Get GPU name from CUDA
	cudaDeviceProp deviceProp;
	cudaGetDeviceProperties(&deviceProp, gpuId[0]);
	gpuName = std::string(deviceProp.name);
}
#endif

// File logger
extern std::mutex logMutex;
extern void logToFile(int gpuIndex, const std::string & msg);

// ------------------------------------------------------------------------------------------

int getInt(string name, char* v) {

	int r;

	try {

		r = std::stoi(string(v));

	}
	catch (std::invalid_argument&) {

		fprintf(stderr, "[ERROR] Invalid %s argument, number expected\n", name.c_str());
		exit(-1);
	}

	return r;
}

void getInts(string name, vector<int>&tokens, const string & text, char sep) {

	size_t start = 0, end = 0;
	tokens.clear();
	int item;

	try {

		while ((end = text.find(sep, start)) != string::npos) {
			item = std::stoi(text.substr(start, end - start));
			tokens.push_back(item);
			start = end + 1;
		}

		item = std::stoi(text.substr(start));
		tokens.push_back(item);

	}
	catch (std::invalid_argument&) {

		fprintf(stderr, "[ERROR] Invalid %s argument, number expected\n", name.c_str());
		exit(-1);
	}
}

void getKeySpace(const string & text, BITCRACK_PARAM * bc, Int & maxKey)
{
	size_t start = 0, end = 0;
	string item;

	try
	{
		if ((end = text.find(':', start)) != string::npos)
		{
			item = std::string(text.substr(start, end));
			start = end + 1;
		}
		else
		{
			item = std::string(text);
		}

		if (item.length() == 0)
		{
			bc->ksStart.SetInt32(1);
		}
		else if (item.length() > 64)
		{
			fprintf(stderr, "[ERROR] keyspaceSTART: invalid privkey (64 length)\n");
			exit(-1);
		}
		else
		{
			item.insert(0, 64 - item.length(), '0');
			for (int i = 0; i < 32; i++)
			{
				unsigned char my1ch = 0;
				if (sscanf(&item[2 * i], "%02hhX", &my1ch)) {};
				bc->ksStart.SetByte(31 - i, my1ch);
			}
		}

		if (start != 0 && (end = text.find('+', start)) != string::npos)
		{
			item = std::string(text.substr(end + 1));
			if (item.length() > 64 || item.length() == 0)
			{
				fprintf(stderr, "[ERROR] keyspace__END: invalid privkey (64 length)\n");
				exit(-1);
			}

			item.insert(0, 64 - item.length(), '0');

			for (int i = 0; i < 32; i++)
			{
				unsigned char my1ch = 0;
				if (sscanf(&item[2 * i], "%02hhX", &my1ch)) {};
				bc->ksFinish.SetByte(31 - i, my1ch);
			}

			bc->ksFinish.Add(&bc->ksStart);
		}
		else if (start != 0)
		{
			item = std::string(text.substr(start));

			if (item.length() > 64 || item.length() == 0)
			{
				fprintf(stderr, "[ERROR] keyspace__END: invalid privkey (64 length)\n");
				exit(-1);
			}

			item.insert(0, 64 - item.length(), '0');

			for (int i = 0; i < 32; i++)
			{
				unsigned char my1ch = 0;
				if (scanf(&item[2 * i], "%02hhX", &my1ch)) {};
				bc->ksFinish.SetByte(31 - i, my1ch);
			}
		}
		else
		{
			bc->ksFinish.Set(&maxKey);
		}
	}
	catch (std::invalid_argument&)
	{
		fprintf(stderr, "[ERROR] Invalid --keyspace argument \n");
		exit(-1);
	}
}

void checkKeySpace(BITCRACK_PARAM * bc, Int & maxKey)
{
	if (bc->ksStart.IsGreater(&maxKey) || bc->ksFinish.IsGreater(&maxKey))
	{
		fprintf(stderr, "[ERROR] START/END IsGreater %s \n", maxKey.GetBase16().c_str());
		exit(-1);
	}

	if (bc->ksFinish.IsLowerOrEqual(&bc->ksStart))
	{
		fprintf(stderr, "[ERROR] END IsLowerOrEqual START \n");
		exit(-1);
	}

	if (bc->ksFinish.IsLowerOrEqual(&bc->ksNext))
	{
		fprintf(stderr, "[ERROR] END: IsLowerOrEqual NEXT \n");
		exit(-1);
	}

	return;
}

void parseFile(string fileName, vector<string>&lines) {

	// Get file size
	FILE* fp = fopen(fileName.c_str(), "rb");
	if (fp == NULL) {
		fprintf(stderr, "[ERROR] ParseFile: cannot open %s %s\n", fileName.c_str(), strerror(errno));
		exit(-1);
	}
	fseek(fp, 0L, SEEK_END);
	size_t sz = ftell(fp);
	size_t nbAddr = sz / 33; /* Upper approximation */
	bool loaddingProgress = sz > 100000;
	fclose(fp);

	// Parse file
	int nbLine = 0;
	string line;
	ifstream inFile(fileName);
	lines.reserve(nbAddr);
	while (getline(inFile, line)) {

		// Remove ending \r\n
		int l = (int)line.length() - 1;
		while (l >= 0 && isspace(line.at(l))) {
			line.pop_back();
			l--;
		}

		if (line.length() > 0) {
			lines.push_back(line);
			nbLine++;
			if (loaddingProgress) {
				if ((nbLine % 50000) == 0)
					fprintf(stdout, "[Loading input file %5.1f%%]\r", ((double)nbLine * 100.0) / ((double)(nbAddr) * 33.0 / 34.0));
			}
		}
	}

	if (loaddingProgress)
		fprintf(stdout, "[Loading input file 100.0%%]\n");
}

void generateKeyPair(Secp256K1 * secp, string seed, int searchMode, bool paranoiacSeed) {

	if (seed.length() < 8) {
		fprintf(stderr, "[ERROR] Use a seed of at leats 8 characters to generate a key pair\n");
		fprintf(stderr, "Ex: VanitySearch -s \"A Strong Password\" -kp\n");
		exit(-1);
	}

	if (searchMode == SEARCH_BOTH) {
		fprintf(stderr, "[ERROR] Use compressed or uncompressed to generate a key pair\n");
		exit(-1);
	}

	bool compressed = (searchMode == SEARCH_COMPRESSED);

	string salt = "0";
	unsigned char hseed[64];
	pbkdf2_hmac_sha512(hseed, 64, (const uint8_t*)seed.c_str(), seed.length(),
		(const uint8_t*)salt.c_str(), salt.length(),
		2048);

	Int privKey;
	privKey.SetInt32(0);
	sha256(hseed, 64, (unsigned char*)privKey.bits64);
	Point p = secp->ComputePublicKey(&privKey);
	fprintf(stdout, "Priv : %s\n", secp->GetPrivAddress(compressed, privKey).c_str());
	fprintf(stdout, "Pub  : %s\n", secp->GetPublicKeyHex(compressed, p).c_str());
}

void outputAdd(string outputFile, int addrType, string addr, string pAddr, string pAddrHex) {

	FILE* f = stdout;
	bool needToClose = false;

	if (outputFile.length() > 0) {
		f = fopen(outputFile.c_str(), "a");
		if (f == NULL) {
			fprintf(stderr, "Cannot open %s for writing\n", outputFile.c_str());
			f = stdout;
		}
		else {
			needToClose = true;
		}
	}

	fprintf(f, "\nPublic Addr: %s\n", addr.c_str());

	switch (addrType) {
	case P2PKH:
		fprintf(f, "Priv (WIF): p2pkh:%s\n", pAddr.c_str());
		break;
	case P2SH:
		fprintf(f, "Priv (WIF): p2wpkh-p2sh:%s\n", pAddr.c_str());
		break;
	case BECH32:
		fprintf(f, "Priv (WIF): p2wpkh:%s\n", pAddr.c_str());
		break;
	}
	fprintf(f, "Priv (HEX): 0x%s\n", pAddrHex.c_str());

	if (needToClose)
		fclose(f);
}

#define CHECK_ADDR()                                           \
  fullPriv.ModAddK1order(&e, &partialPrivKey);                 \
  p = secp->ComputePublicKey(&fullPriv);                       \
  cAddr = secp->GetAddress(addrType, compressed, p);           \
  if (cAddr == addr) {                                         \
    found = true;                                              \
    string pAddr = secp->GetPrivAddress(compressed, fullPriv); \
    string pAddrHex = fullPriv.GetBase16();                    \
    outputAdd(outputFile, addrType, addr, pAddr, pAddrHex);    \
  }

void reconstructAdd(Secp256K1 * secp, string fileName, string outputFile, string privAddr) {

	bool compressed;
	int addrType;
	Int lambda;
	Int lambda2;
	lambda.SetBase16("5363ad4cc05c30e0a5261c028812645a122e22ea20816678df02967c1b23bd72");
	lambda2.SetBase16("ac9c52b33fa3cf1f5ad9e3fd77ed9ba4a880b9fc8ec739c2e0cfc810b51283ce");

	Int privKey = secp->DecodePrivateKey((char*)privAddr.c_str(), &compressed);
	if (privKey.IsNegative())
		exit(-1);

	vector<string> lines;
	parseFile(fileName, lines);

	for (int i = 0; i < (int)lines.size(); i += 2) {

		string addr;
		string partialPrivAddr;

		if (lines[i].substr(0, 10) == "Pub Addr: ") {

			addr = lines[i].substr(10);

			switch (addr.data()[0]) {
			case '1':
				addrType = P2PKH; break;
			case '3':
				addrType = P2SH; break;
			case 'b':
			case 'B':
				addrType = BECH32; break;
			default:
				printf("Invalid partialkey info file at line %d\n", i);
				printf("%s Address format not supported\n", addr.c_str());
				continue;
			}

		}
		else {
			printf("[ERROR] Invalid partialkey info file at line %d (\"Pub Addr: \" expected)\n", i);
			exit(-1);
		}

		if (lines[i + 1].substr(0, 13) == "PartialPriv: ") {
			partialPrivAddr = lines[i + 1].substr(13);
		}
		else {
			printf("[ERROR] Invalid partialkey info file at line %d (\"PartialPriv: \" expected)\n", i);
			exit(-1);
		}

		bool partialMode;
		Int partialPrivKey = secp->DecodePrivateKey((char*)partialPrivAddr.c_str(), &partialMode);
		if (privKey.IsNegative()) {
			printf("[ERROR] Invalid partialkey info file at line %d\n", i);
			exit(-1);
		}

		if (partialMode != compressed) {

			printf("[WARNING] Invalid partialkey at line %d (Wrong compression mode, ignoring key)\n", i);
			continue;

		}
		else {

			// Reconstruct the address
			Int fullPriv;
			Point p;
			Int e;
			string cAddr;
			bool found = false;

			// No sym, no endo
			e.Set(&privKey);
			CHECK_ADDR();


			// No sym, endo 1
			e.Set(&privKey);
			e.ModMulK1order(&lambda);
			CHECK_ADDR();

			// No sym, endo 2
			e.Set(&privKey);
			e.ModMulK1order(&lambda2);
			CHECK_ADDR();

			// sym, no endo
			e.Set(&privKey);
			e.Neg();
			e.Add(&secp->order);
			CHECK_ADDR();

			// sym, endo 1
			e.Set(&privKey);
			e.ModMulK1order(&lambda);
			e.Neg();
			e.Add(&secp->order);
			CHECK_ADDR();

			// sym, endo 2
			e.Set(&privKey);
			e.ModMulK1order(&lambda2);
			e.Neg();
			e.Add(&secp->order);
			CHECK_ADDR();

			if (!found) {
				printf("Unable to reconstruct final key from partialkey line %d\n Addr: %s\n PartKey: %s\n",
					i, addr.c_str(), partialPrivAddr.c_str());
			}
		}
	}
}

// ---------------------------------------------------------------------------
// lanhub pool mode
// ---------------------------------------------------------------------------

namespace {

bool fileExists(const std::string& path) {
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) return false;
	fclose(f);
	return true;
}

std::string exeDirectory() {
	char buf[4096];
	buf[0] = '\0';
#ifdef _WIN32
	DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)sizeof(buf));
	if (n == 0 || n >= sizeof(buf)) return std::string();
	char* slash = strrchr(buf, '\\');
	if (!slash) return std::string();
	*slash = '\0';
	return std::string(buf);
#else
	ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (n <= 0) return std::string();
	buf[n] = '\0';
	char* slash = strrchr(buf, '/');
	if (!slash) return std::string();
	*slash = '\0';
	return std::string(buf);
#endif
}

std::string defaultConfigPath() {
	const char* env = getenv("LANHUB_CONFIG");
	if (env && env[0]) return std::string(env);
	if (fileExists("config.toml")) return std::string("config.toml");
	std::string dir = exeDirectory();
	if (!dir.empty()) {
		std::string candidate = dir + "/config.toml";
		if (fileExists(candidate)) return candidate;
	}
	return std::string("config.toml");
}

bool parseWindowHex(const std::string& hex, Int& out) {
	if (hex.size() != 64) return false;
	std::string copy = hex;
	out.SetBase16(&copy[0]);
	return true;
}

bool validHex64(const std::string& s) {
	if (s.size() != 64) return false;
	for (std::size_t i = 0; i < s.size(); ++i) {
		char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
	}
	return true;
}

bool validHash160Hex(const std::string& s) {
	if (s.size() != 40) return false;
	for (std::size_t i = 0; i < s.size(); ++i) {
		char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
	}
	return true;
}


void saveWinnerKey(const std::string& address, const std::string& key) {
	std::string filename = "WINNER_" + address.substr(0, 8) + ".txt";
	std::ofstream out(filename.c_str());
	if (!out.is_open()) {
		logMessage(DANGER, ("[lanhub] could not write " + filename).c_str());
		return;
	}
	out << "Target Address: " << address << "\n\n";
	out << "Private Key: " << key << "\n";
	out.close();
	logMessage(SUCCESS, ("[lanhub] private key saved to " + filename).c_str());
}

void printUsageLanHub() {
	fprintf(stdout, "VanitySearch lanhub client\n");
	fprintf(stdout, "  -config <file>   TOML config (default: config.toml / LANHUB_CONFIG)\n");
	fprintf(stdout, "  -worker <name>   display name (overrides [remote] worker_name)\n");
	fprintf(stdout, "  -gpuId <id>      GPU index (default from [remote] gpu_index or 0)\n");
	fprintf(stdout, "  -puzzle <n>      expected puzzle number (hub value wins)\n");
	fprintf(stdout, "  -capability <n>  keys per claim (overrides [remote] capability)\n");
	fprintf(stdout, "  -l               list CUDA devices\n");
}

} // namespace

int main(int argc, char* argv[]) {

	setbuf(stdout, NULL);
	setbuf(stderr, NULL);

	installShutdownHandlers();

	// -l must work even without a config file.
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "-l") == 0) {
			GPUEngine::PrintCudaInfo();
			return 0;
		}
	}

	std::string configPath = defaultConfigPath();
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "-config") == 0 && i + 1 < argc) {
			configPath = argv[++i];
		}
	}

	std::string configError;
	PoolConfig cfg = PoolConfig::loadFromFile(configPath, configError);
	if (!configError.empty()) {
		logMessage(DANGER, ("[lanhub] " + configError).c_str());
		return 1;
	}

	int currentGpuIndex = cfg.gpuIndex;
	vector<int> gpuId = { currentGpuIndex };
	vector<int> gridSize;
	vector<string> address;
	std::string outputFile;
	uint32_t maxFound = 65536;
	bool stop = false;

	for (int a = 1; a < argc; ++a) {
		if (strcmp(argv[a], "-config") == 0) {
			if (a + 1 >= argc) { printUsageLanHub(); return 1; }
			++a;
		} else if (strcmp(argv[a], "-gpu") == 0) {
			// Kept for compatibility with the old launcher scripts; GPU selection
			// is done with -gpuId.
		} else if (strcmp(argv[a], "-gpuId") == 0) {
			if (a + 1 >= argc) { printUsageLanHub(); return 1; }
			++a;
			try {
				currentGpuIndex = std::stoi(argv[a]);
			} catch (const std::exception&) {
				logMessage(DANGER, "[lanhub] invalid -gpuId value");
				return 1;
			}
			getInts("gpuId", gpuId, std::string(argv[a]), ',');
			cfg.gpuIndex = currentGpuIndex;
		} else if (strcmp(argv[a], "-worker") == 0) {
			if (a + 1 >= argc) { printUsageLanHub(); return 1; }
			cfg.workerName = argv[++a];
		} else if (strcmp(argv[a], "-puzzle") == 0) {
			if (a + 1 >= argc) { printUsageLanHub(); return 1; }
			cfg.targetPuzzle = atoi(argv[++a]);
		} else if (strcmp(argv[a], "-capability") == 0) {
			if (a + 1 >= argc) { printUsageLanHub(); return 1; }
			std::uint64_t v = 0;
			if (!PoolConfig::parseUInt64(argv[a + 1], v)) {
				logMessage(DANGER, "[lanhub] invalid -capability value");
				return 1;
			}
			cfg.capability = v;
			++a;
		} else if (strcmp(argv[a], "-g") == 0) {
			if (a + 1 >= argc) { printUsageLanHub(); return 1; }
			++a;
			getInts("gridSize", gridSize, std::string(argv[a]), ',');
		} else {
			logMessage(DANGER, (std::string("[lanhub] unexpected argument: ") + argv[a]).c_str());
			printUsageLanHub();
			return 1;
		}
	}

	if (cfg.capability > (1ull << 41)) cfg.capability = 1ull << 41;
	if (!cfg.validate(configError)) {
		logMessage(DANGER, ("[lanhub] configuration error: " + configError).c_str());
		return 1;
	}

	if (gridSize.size() == 0) {
		for (int i = 0; i < (int)gpuId.size(); ++i) {
			gridSize.push_back(-1);
			gridSize.push_back(128);
		}
	} else if (gridSize.size() != gpuId.size() * 2) {
		logMessage(DANGER, "[lanhub] invalid gridSize/gpuId argument");
		return 1;
	}
	if (gpuId.empty()) gpuId.push_back(currentGpuIndex);

	// Global init
	Timer::Init();
	Secp256K1* secp = new Secp256K1();
	secp->Init();

	int searchMode = SEARCH_COMPRESSED;
	if (cfg.checkCompressedPk && cfg.checkUncompressedPk) searchMode = SEARCH_BOTH;
	else if (!cfg.checkCompressedPk && cfg.checkUncompressedPk) searchMode = SEARCH_UNCOMPRESSED;

	logMessage(INFO, ("[lanhub] config: " + configPath).c_str());

	// Resolve the GPU name for logs (and fail early if CUDA is unusable).
	{
		GPUEngine g(0, 0, currentGpuIndex, 0);
		std::string text = g.deviceName.c_str();
		std::regex re(R"(GPU #\d+\s+(.*?)\s+\()");
		std::smatch match;
		if (std::regex_search(text, match, re)) cfg.gpuName = match[1].str();
	}

	// Keys scanned by windows that already finished; the heartbeat provider
	// adds the live window's progress on top of this.
	uint64_t scannedKeysDone = 0;

	PoolClient client(cfg, secp);

	// Heartbeat telemetry (lanhub §6): process-cumulative keys + the smoothed
	// scan rate the terminal shows.  The provider runs on the heartbeat thread
	// while the main thread is blocked inside Search().
	client.setProgressProvider([&]() {
		PoolProgress progress;
		std::lock_guard<std::mutex> lock(gSearchTelemetryMutex);
		progress.keys = scannedKeysDone;
		if (VanitySearch* v = gActiveSearch.load()) {
			progress.keys += v->getScannedKeys();
			progress.rate = v->getScanRate();
		}
		return progress;
	});

	// Give a claimed window back to the hub instead of letting the lease expire.
	// release() also cancels the active pow task, so a re-claim starts clean.
	auto releaseChunkOnShutdown = [&](long long chunkId, const char* why) {
		LanHubReply rel;
		std::string relError;
		if (!client.releaseChunk(chunkId, rel, relError)) {
			logMessage(DANGER, ("[lanhub] chunk " + std::to_string(chunkId) + " release failed (" +
				why + "): " + relError + "; the hub will reclaim it when the lease expires").c_str());
			logToFile(cfg.gpuIndex, "chunk " + std::to_string(chunkId) +
				" release failed (" + why + "): " + relError);
			return;
		}
		if (rel.httpStatus == 200) {
			logMessage(SUCCESS, ("[lanhub] chunk " + std::to_string(chunkId) + " released (" +
				why + ")").c_str());
			logToFile(cfg.gpuIndex, "chunk " + std::to_string(chunkId) +
				" released (" + why + ")");
		} else {
			logMessage(WARNING, ("[lanhub] chunk " + std::to_string(chunkId) +
				" was not released (HTTP " + std::to_string(rel.httpStatus) + "): " +
				rel.detail).c_str());
			logToFile(cfg.gpuIndex, "chunk " + std::to_string(chunkId) + " release HTTP " +
				std::to_string(rel.httpStatus) + ": " + rel.detail);
		}
	};

	std::string initError;
	bool ready = false;
	for (int attempt = 0; attempt < 18; ++attempt) {
		if (client.init(initError)) {
			ready = true;
			break;
		}
		logMessage(DANGER, ("[lanhub] init failed: " + initError).c_str());
		if (shutdownRequested()) break;
		logMessage(INFO, "[lanhub] retrying in 5 seconds...");
		if (!sleepUnlessShutdown(5000)) break;
	}
	if (!ready) {
		if (shutdownRequested()) {
			logMessage(INFO, "[lanhub] interrupted before the first claim; nothing to release");
		} else {
			logMessage(DANGER, "[lanhub] could not connect to the hub");
		}
		delete secp;
		return shutdownRequested() ? EXIT_INTERRUPTED : 1;
	}

	LanHubStatus status = client.status();
	if (status.solved) {
		logMessage(SUCCESS, "[lanhub] puzzle is already solved; nothing to do");
		delete secp;
		return 0;
	}
	if (status.terminated) {
		logMessage(DANGER, ("[lanhub] hub is terminated: " + client.lastDetail()).c_str());
		delete secp;
		return 0;
	}

	// The hub reports which public-key forms the puzzle address uses.  Prefer
	// that over the config flags (which remain the fallback); pow proofs always
	// need the compressed pipeline.
	{
		bool useCompressed = status.checkCompressed;
		bool useUncompressed = status.checkUncompressed;
		if (!useCompressed && !useUncompressed) {
			useCompressed = cfg.checkCompressedPk;
			useUncompressed = cfg.checkUncompressedPk;
		}
		if (!useCompressed && !useUncompressed) useCompressed = true;
		searchMode = (useCompressed && useUncompressed) ? SEARCH_BOTH :
			(useUncompressed ? SEARCH_UNCOMPRESSED : SEARCH_COMPRESSED);
	}

	std::string target = status.target;

	// The proof targets are hash160 values, so route the real target through the
	// same hash160 representation.  For a legacy/P2WPKH target this produces the
	// same address string; it also makes mixed address types impossible.
	std::string targetHash160Hex;
	bool haveTargetHash = false;
	{
		std::string decodedHash;
		std::string targetError;
		if (LanHubCrypto::hash160FromAddress(target, decodedHash, targetError)) {
			targetHash160Hex = decodedHash;
			haveTargetHash = true;
			std::string statusHash = PoolConfig::trim(status.hash160);
			for (std::size_t i = 0; i < statusHash.size(); ++i) {
				if (statusHash[i] >= 'A' && statusHash[i] <= 'F') {
					statusHash[i] = (char)(statusHash[i] - 'A' + 'a');
				}
			}
			if (validHash160Hex(statusHash) && statusHash != decodedHash) {
				logMessage(WARNING, "[lanhub] /api/status hash160 does not match the target address; "
					"using the target address");
			}
		} else {
			logMessage(WARNING, ("[lanhub] target address cannot be mapped to hash160: " + targetError).c_str());
			if (validHash160Hex(status.hash160)) {
				logMessage(WARNING, "[lanhub] ignoring /api/status hash160 because the target "
					"address type is not a pubkey hash");
			}
		}
	}
	std::string targetMatchAddr = target;
	if (haveTargetHash) {
		targetMatchAddr = client.proofAddressForHash160(targetHash160Hex);
		if (targetMatchAddr.empty()) {
			logMessage(DANGER, "[lanhub] could not build a hash160 target address");
			haveTargetHash = false;
			targetMatchAddr = target;
		}
	}
	if (!haveTargetHash && cfg.powOptIn && status.powEnabled && client.authenticated()) {
		logMessage(DANGER, "[lanhub] hub has pow enabled but the target address is not a "
			"pubkey-hash target (P2PKH/P2WPKH); refusing to run a proof loop that can never verify");
		delete secp;
		return 1;
	}

	int exitCode = 0;
	std::map<long long, int> chunkFailures;

	// A narrow window near the end of the keyspace can be impossible for this
	// GPU/thread configuration to scan exhaustively.  Releasing it lets another
	// worker take it, but if the hub keeps handing the same chunk back we must
	// stop instead of spinning forever.
	auto noteChunkFailure = [&](long long chunkId, const std::string& why) -> bool {
		int& count = chunkFailures[chunkId];
		++count;
		if (count >= 3) {
			logMessage(DANGER, ("[lanhub] chunk " + std::to_string(chunkId) + " failed " +
				std::to_string(count) + " times (" + why + "); stopping").c_str());
			exitCode = 1;
			return true;
		}
		return false;
	};

	while (true) {

		if (shutdownRequested()) break;

		LanHubClaim claim;
		std::string claimError;
		if (!client.claim(claim, claimError)) {
			logMessage(DANGER, ("[lanhub] claim failed: " + claimError).c_str());
			if (!sleepUnlessShutdown(5000)) break;
			continue;
		}
		if (!claimError.empty()) {
			logMessage(WARNING, ("[lanhub] claim: " + claimError).c_str());
		}

		if (shutdownRequested()) {
			// The claim has already handed us a lease; give it back before exiting
			// instead of leaving it to the hub's TTL.
			for (std::size_t i = 0; i < claim.chunks.size(); ++i) {
				if (claim.chunks[i].id > 0) {
					releaseChunkOnShutdown(claim.chunks[i].id, "interrupted after claim");
				}
			}
			break;
		}

		if (claim.terminated) {
			logMessage(DANGER, ("[lanhub] hub terminated all clients: " + claim.detail).c_str());
			break;
		}
		if (claim.solved || client.solved()) {
			logMessage(SUCCESS, "[lanhub] puzzle was solved by another worker; stopping");
			break;
		}
		if (claim.granted <= 0 || claim.chunks.empty()) {
			LanHubStatus st;
			std::string stError;
			if (client.fetchStatus(st, stError)) {
				if (st.solved) {
					logMessage(SUCCESS, "[lanhub] puzzle solved; stopping");
					break;
				}
				if (st.terminated) {
					logMessage(DANGER, ("[lanhub] hub terminated: " + client.lastDetail()).c_str());
					break;
				}
				if (st.totalChunks > 0 && st.completedChunks >= st.totalChunks) {
					logMessage(SUCCESS, "[lanhub] all chunks finished; stopping");
					break;
				}
			}
			if (!sleepUnlessShutdown(2000)) break;
			continue;
		}

		LanHubChunk chunk = claim.chunks[0];
		if (chunk.id <= 0 || !validHex64(chunk.currentHex) || !validHex64(chunk.endHex)) {
			logMessage(DANGER, "[lanhub] malformed chunk in claim response");
			if (chunk.id > 0) {
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
			}
			continue;
		}

		Int ksStart;
		Int ksFinish;
		if (!parseWindowHex(chunk.currentHex, ksStart) || !parseWindowHex(chunk.endHex, ksFinish) ||
			ksFinish.IsLowerOrEqual(&ksStart)) {
			logMessage(DANGER, "[lanhub] invalid chunk window");
			LanHubReply rel;
			std::string relError;
			client.releaseChunk(chunk.id, rel, relError);
			continue;
		}

		if (chunk.hasTask) {
			if (chunk.task.xHex != chunk.currentHex || chunk.task.yHex != chunk.endHex) {
				logMessage(DANGER, "[lanhub] pow task window does not match the chunk; releasing");
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
				continue;
			}
		}

		// Build the address list: the real puzzle target plus one synthetic
		// P2PKH address per pow proof hash160.  VanitySearch compares hash160
		// values internally, so this reuses the existing scanning core as-is.
		address.clear();
		if (chunk.hasTask && !haveTargetHash) {
			logMessage(DANGER, "[lanhub] pow window needs a hash160-compatible target; releasing");
			LanHubReply rel;
			std::string relError;
			client.releaseChunk(chunk.id, rel, relError);
			continue;
		}
		address.push_back(haveTargetHash ? targetMatchAddr : target);
		for (std::size_t i = 0; i < chunk.task.proofHash160s.size(); ++i) {
			std::string proofAddr = client.proofAddressForHash160(chunk.task.proofHash160s[i]);
			if (proofAddr.empty()) {
				logMessage(DANGER, "[lanhub] invalid proof hash160 in pow task");
				address.clear();
				break;
			}
			address.push_back(proofAddr);
		}
		if (address.empty()) {
			if (noteChunkFailure(chunk.id, "invalid proof hash160")) break;
			LanHubReply rel;
			std::string relError;
			client.releaseChunk(chunk.id, rel, relError);
			continue;
		}

		BITCRACK_PARAM bitcrack;
		BITCRACK_PARAM* bc = &bitcrack;
		bc->ksStart.Set(&ksStart);
		bc->ksNext.Set(&ksStart);
		bc->ksFinish.Set(&ksFinish);

		// The core exits on malformed keyspaces; check here so a bad claim never
		// kills the process.
		Int maxKey;
		maxKey.SetBase16("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140");
		if (bc->ksStart.IsGreater(&maxKey) || bc->ksFinish.IsGreater(&maxKey) ||
			bc->ksFinish.IsLowerOrEqual(&bc->ksStart)) {
			logMessage(DANGER, "[lanhub] chunk window is outside the secp256k1 range");
			LanHubReply rel;
			std::string relError;
			client.releaseChunk(chunk.id, rel, relError);
			continue;
		}

		printf("========================================\n");
		printf("[*] Chunk              => %lld\n", chunk.id);
		printf("[*] Window             => [%s, %s)\n", chunk.currentHex.c_str(), chunk.endHex.c_str());
		printf("[*] Target             => %s\n", target.c_str());
		printf("[*] Target hash160     => %s%s\n", targetHash160Hex.c_str(),
			haveTargetHash ? "" : " (not hash160-compatible)");
		printf("[*] PoW proofs         => %lu\n", (unsigned long)chunk.task.proofHash160s.size());
		printf("========================================\n");

		if (shutdownRequested()) {
			releaseChunkOnShutdown(chunk.id, "interrupted before the scan");
			break;
		}

		client.beginChunk(chunk);

		// lanhub proof targets are hash160(compressed pubkey).  If the operator
		// configured an uncompressed-only search we still need the compressed
		// pipeline for the proof keys, so widen the mode for pow chunks.
		int chunkSearchMode = searchMode;
		if (chunk.hasTask && chunkSearchMode == SEARCH_UNCOMPRESSED) chunkSearchMode = SEARCH_BOTH;

		VanitySearch* v = new VanitySearch(secp, address, chunkSearchMode, stop,
			outputFile, maxFound, bc);

		// Register before the scan starts: a Ctrl+C that lands between the check
		// above and Search() must abort this window instead of scanning it to the
		// end first.
		gActiveSearch.store(v);
		if (shutdownRequested()) v->requestStop();

		std::atomic<bool> winSubmitted(false);
		std::atomic<bool> winFailed(false);
		v->setKeyFoundCallback([&](std::string addr, std::string key) {
			client.onKeyFound(addr, key);

			if (addr == targetMatchAddr) {
				if (!winSubmitted.exchange(true)) {
					printf("\n*** TARGET KEY FOUND! ***\n");
					printf("Address: %s\n", target.c_str());
					saveWinnerKey(target, key);
					logToFile(cfg.gpuIndex, "*** TARGET KEY FOUND! *** " + target +
						" (private key saved locally)");

					LanHubReply winReply;
					std::string winError;
					bool delivered = false;
					for (int attempt = 0; attempt < 5; ++attempt) {
						if (client.submitWin(chunk.id, key, winReply, winError)) {
							delivered = true;
							break;
						}
						logMessage(DANGER, ("[lanhub] win report failed: " + winError +
							"; retrying in 2s").c_str());
						std::this_thread::sleep_for(std::chrono::seconds(2));
					}
					if (!delivered) {
						winFailed.store(true);
						logMessage(DANGER, "[lanhub] cannot report the win; the found key is saved locally");
					} else if (winReply.httpStatus == 200) {
						logMessage(SUCCESS, "[lanhub] win accepted by the hub");
					} else if (winReply.httpStatus == 409) {
						logMessage(WARNING, "[lanhub] another worker already solved the puzzle; key was still sent");
					} else if (winReply.httpStatus == 404) {
						logMessage(WARNING, "[lanhub] win lease was lost; external win was also rejected");
					} else {
						winFailed.store(true);
						logMessage(DANGER, ("[lanhub] win report HTTP " +
							std::to_string(winReply.httpStatus) + ": " + winReply.detail).c_str());
					}
				}
			}
		});

		v->Search(gpuId, gridSize);

		// Retire the live scan and fold its keys into the cumulative counter
		// the heartbeat reports.  Holding the same mutex the provider takes
		// makes the heartbeat's read of *v safe against the delete below.
		{
			std::lock_guard<std::mutex> lock(gSearchTelemetryMutex);
			gActiveSearch.store(NULL);
			scannedKeysDone += v->getScannedKeys();
		}

		client.endChunk();
		delete v;

		if (shutdownRequested()) {
			// Ctrl+C stopped the scan; give the window back instead of leaving the
			// hub waiting for the lease TTL.  A reported win already terminated the
			// chunk on the hub, so there is nothing left to release.
			if (client.winReported() || client.winLost()) {
				logMessage(INFO, "[lanhub] interrupted after the win report; chunk is already finalized");
			} else {
				releaseChunkOnShutdown(chunk.id, "interrupted during the scan");
			}
			break;
		}

		if (winFailed.load()) {
			logMessage(DANGER, "[lanhub] stopping: target key found but the hub did not accept the win report");
			exitCode = 1;
			break;
		}
		if (client.winReported()) {
			logMessage(SUCCESS, "[lanhub] puzzle solved on this worker");
			break;
		}
		if (client.winLost()) {
			logMessage(WARNING, ("[lanhub] win was not accepted (already solved or lease lost); "
				"the private key was kept locally. " + client.lastDetail()).c_str());
			break;
		}
		if (client.terminated()) {
			logMessage(DANGER, ("[lanhub] hub terminated: " + client.lastDetail()).c_str());
			break;
		}
		if (client.solved()) {
			logMessage(SUCCESS, "[lanhub] puzzle solved elsewhere; stopping");
			break;
		}
		if (client.leaseLost()) {
			logMessage(WARNING, "[lanhub] lease was lost; claiming a new window");
			continue;
		}

		if (chunk.hasTask) {
			if (!client.hasAllProofKeys()) {
				logMessage(DANGER, ("[lanhub] pow proof keys incomplete: found " +
					std::to_string(client.proofKeyCount()) + " / " +
					std::to_string(chunk.task.proofHash160s.size()) + "; releasing window").c_str());
				if (noteChunkFailure(chunk.id, "pow proofs incomplete")) break;
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
				continue;
			}

			std::string digestError;
			std::string digest = client.buildProofDigest(digestError);
			if (digest.empty()) {
				logMessage(DANGER, ("[lanhub] cannot build pow digest: " + digestError).c_str());
				if (noteChunkFailure(chunk.id, "pow digest build failed")) break;
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
				continue;
			}

			LanHubReply powReply;
			bool submitted = false;
			std::string powError;
			for (int attempt = 0; attempt < 3; ++attempt) {
				if (client.submitPow(chunk, digest, powReply, powError)) {
					submitted = true;
					break;
				}
				// Only digest mismatches are retryable with the same task; a
				// transport error is retried a few times, then we give up and
				// release (the hub cancels the task, no partial credit).
				logMessage(DANGER, ("[lanhub] pow submit failed: " + powError).c_str());
				std::this_thread::sleep_for(std::chrono::seconds(2));
			}

			if (submitted && powReply.httpStatus == 200) {
				logMessage(SUCCESS, ("[lanhub] pow verified, keys_scanned=" +
					std::to_string(powReply.keysScanned)).c_str());
			} else if (submitted && powReply.httpStatus == 400) {
				logMessage(DANGER, "[lanhub] pow digest rejected (window was not fully scanned); releasing");
				if (noteChunkFailure(chunk.id, "pow digest rejected")) break;
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
			} else if (submitted && (powReply.httpStatus == 404 || powReply.httpStatus == 409)) {
				logMessage(WARNING, "[lanhub] pow task/lease no longer valid; claiming again");
			} else {
				logMessage(DANGER, "[lanhub] giving up on this window; releasing");
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
			}
		} else {
			LanHubReply doneReply;
			bool done = false;
			std::string doneError;
			for (int attempt = 0; attempt < 3; ++attempt) {
				if (client.doneChunk(chunk.id, doneReply, doneError)) {
					done = true;
					break;
				}
				logMessage(DANGER, ("[lanhub] done failed: " + doneError).c_str());
				std::this_thread::sleep_for(std::chrono::seconds(2));
			}
			if (!done || (doneReply.httpStatus != 200 && doneReply.httpStatus != 404)) {
				logMessage(DANGER, "[lanhub] done failed; releasing window");
				LanHubReply rel;
				std::string relError;
				client.releaseChunk(chunk.id, rel, relError);
			}
		}

		if (!sleepUnlessShutdown(1000)) break;
	}

	if (shutdownRequested()) {
		logMessage(INFO, "[lanhub] shutdown complete");
		exitCode = EXIT_INTERRUPTED;
	}

	delete secp;
	return exitCode;
}
