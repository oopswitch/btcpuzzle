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

#ifndef VANITYH
#define VANITYH

#include <string>
#include <functional>
#include <vector>
#include <atomic>
#include "SECP256k1.h"
#include "GPU/GPUEngine.h"
#ifdef WIN64
#include <Windows.h>
#endif

class VanitySearch;

#ifdef WIN64
//typedef HANDLE THREAD_HANDLE;
#define LOCK(mutex) WaitForSingleObject(mutex,INFINITE);
#define UNLOCK(mutex) ReleaseMutex(mutex);
#else
//typedef pthread_t THREAD_HANDLE;
#define LOCK(mutex)  pthread_mutex_lock(&(mutex));
#define UNLOCK(mutex) pthread_mutex_unlock(&(mutex));
#endif

typedef struct {

	VanitySearch* obj;
	int  threadId;
	bool isRunning;
	bool hasStarted;
	int  gridSizeX;
	int  gridSizeY;
	int  gpuId;
	Int  THnextKey;

} TH_PARAM;

typedef struct {

	char* address;
	int addressLength;
	address_t sAddress;
	bool* found;

	// For dreamer ;)
	bool isFull;
	addressl_t lAddress;
	uint8_t hash160[20];

} ADDRESS_ITEM;

typedef struct {

	std::vector<ADDRESS_ITEM>* items;
	bool found;

} ADDRESS_TABLE_ITEM;

typedef struct {

	Int  ksStart;
	Int  ksNext;
	Int  ksFinish;

} BITCRACK_PARAM;

class VanitySearch {

	// Pool mode callback
	typedef std::function<void(std::string, std::string)> KeyFoundCallback;

public:

	VanitySearch(Secp256K1* secp, std::vector<std::string>& address, int searchMode,
		bool stop, std::string outputFile, uint32_t maxFound, BITCRACK_PARAM* bc);

	void Search(std::vector<int> gpuId, std::vector<int> gridSize);

	// Aborts the running (or the next) Search() from any thread.  Used by the
	// Ctrl+C handler so a shutdown does not have to wait for the chunk to be
	// scanned to the end before the client can release the lease.
	void requestStop();

	// Live scan telemetry, polled by the pool client's heartbeat thread while
	// the main thread is blocked in Search().  scannedKeys is the number of
	// keys covered by the current scan, scanRate the smoothed keys/s printed
	// on the terminal.  Both read 0 before the first batch / when idle.
	uint64_t getScannedKeys() const { return scannedKeys.load(std::memory_order_relaxed); }
	double getScanRate() const { return scanRate.load(std::memory_order_relaxed); }

	void FindKeyGPU(TH_PARAM* p);
	void setKeyFoundCallback(KeyFoundCallback cb) {
		keyCallback = cb;
	}

private:

	std::string GetHex(std::vector<unsigned char>& buffer);
	std::string GetExpectedTimeBitCrack(double keyRate, double keyCount, BITCRACK_PARAM* bc);
	bool checkPrivKey(std::string addr, Int& key, int32_t incr, int endomorphism, bool mode);
	void checkAddr(int prefIdx, uint8_t* hash160, Int& key, int32_t incr, int endomorphism, bool mode);
	void checkAddrSSE(uint8_t* h1, uint8_t* h2, uint8_t* h3, uint8_t* h4,
		int32_t incr1, int32_t incr2, int32_t incr3, int32_t incr4,
		Int& key, int endomorphism, bool mode);
	void checkAddresses(bool compressed, Int key, int i, Point p1);
	void checkAddressesSSE(bool compressed, Int key, int i, Point p1, Point p2, Point p3, Point p4);
	void output(std::string addr, std::string pAddr, std::string pAddrHex, std::string pubKey);

#ifdef WIN64
	HANDLE mutex;
	HANDLE ghMutex;
#else
	pthread_mutex_t  mutex;
	pthread_mutex_t  ghMutex;
#endif	

	bool isAlive(TH_PARAM* p);
	bool isSingularAddress(std::string pref);
	bool hasStarted(TH_PARAM* p);
	uint64_t getGPUCount();
	bool initAddress(std::string& address, ADDRESS_ITEM* it);
	void updateFound();
	void getGPUStartingKeys(Int& tRangeStart, Int& tRangeEnd, int groupSize, int numThreadsGPU, Int* privateKeys, Point* publicKeys);
	void getGPUStartingKeysMT(Int& tRangeStart, Int& tRangeEnd, int groupSize, int numThreadsGPU, Int* privateKeys, Point* publicKeys);
	void enumCaseUnsentiveAddress(std::string s, std::vector<std::string>& list);

	Secp256K1* secp;
	Int startKey;
	uint64_t      counters[256];
	double startTime;
	KeyFoundCallback keyCallback;
	int searchType;
	int searchMode;
	bool stopWhenFound;
	std::atomic<bool> endOfSearch;
	// Snapshots published for the heartbeat thread.  Relaxed atomics: the
	// reader only wants "recent", never a synchronised value.
	std::atomic<uint64_t> scannedKeys;
	std::atomic<double> scanRate;
	// Sticky: set by requestStop() and never cleared by Search(), so a Ctrl+C
	// that lands just before Search() starts still aborts that window.
	std::atomic<bool> stopRequested;
	int numGPUs;
	int nbFoundKey;
	uint32_t nbAddress;
	std::string outputFile;
	bool useSSE;
	uint32_t maxFound;
	std::vector<ADDRESS_TABLE_ITEM> addresses;
	std::vector<address_t> usedAddress;
	std::vector<LADDRESS> usedAddressL;
	std::vector<std::string>& inputAddresses;

	BITCRACK_PARAM* bc;
	void saveProgress(TH_PARAM* p, Int& lastSaveKey, BITCRACK_PARAM* bc);

	Int firstGPUThreadLastPrivateKey;

	Int beta;
	Int lambda;
	Int beta2;
	Int lambda2;
};

#endif // VANITYH
