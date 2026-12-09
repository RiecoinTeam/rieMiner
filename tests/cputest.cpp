// (c) 2026 rieMiner contributors
// Tests of the operating system independent functions of CpuInfo and of the automatic Sieve Workers rule.
// Build and run from the source directory: g++ -std=c++17 -Wall -Wextra -I . -o cputest tests/cputest.cpp CpuInfo.cpp && ./cputest
// A scratch directory (default .tmp/cgroups) is used to build fake Cgroup file systems.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif
#include "CpuInfo.hpp"

static int failures(0);
#define CHECK(expression) do {if (!(expression)) {std::cout << "FAILED line " << __LINE__ << ": " << #expression << std::endl; failures++;}} while (0)

static void makeDirectories(const std::string &path) { // Like mkdir -p
	for (size_t i(1) ; i <= path.size() ; i++) {
		if (i == path.size() || path[i] == '/') {
#ifdef _WIN32
			_mkdir(path.substr(0, i).c_str());
#else
			mkdir(path.substr(0, i).c_str(), 0777);
#endif
		}
	}
}
static void writeFile(const std::string &directory, const std::string &name, const std::string &content) {
	makeDirectories(directory);
	std::ofstream file(directory + "/" + name, std::ios::out | std::ios::binary | std::ios::trunc);
	file << content;
}

// The rule of Stella::Instance::init for the Fermat Tests with 28 bit limbs (7-tuples), see Stella.cpp. Kept in sync by hand.
static int sieveWorkers28(const int threads, const double targetBits) {
	double proportion(std::exp(-0.0013*(targetBits - 40.)));
	if (proportion > 1.) proportion = 1.;
	proportion = 2.5*proportion/(1. + 1.5*proportion);
	if (proportion > 0.42) proportion = 0.42;
	return std::min(static_cast<int>(std::ceil(proportion*threads)), threads - 1);
}

int main(int argc, char** argv) {
	using namespace CpuInfo;
	const std::string scratch(argc >= 2 ? argv[1] : ".tmp/cgroups");
	
	CHECK(parseCpuList("0-3,8") == 5);
	CHECK(parseCpuList("0-127") == 128);
	CHECK(parseCpuList("0-127\n") == 128);
	CHECK(parseCpuList("") == 0);
	CHECK(parseCpuList("5") == 1);
	CHECK(parseCpuList("0,0-1,1") == 2);
	CHECK(parseCpuList("garbage,2-x,3") == 1);
	CHECK((parseCpuListIds("8,0-3") == std::vector<uint32_t>{0, 1, 2, 3, 8}));
	
	CHECK(parseCgroupV2CpuMax("max 100000") == 0.);
	CHECK(parseCgroupV2CpuMax("max 100000\n") == 0.);
	CHECK(parseCgroupV2CpuMax("150000 100000") == 1.5);
	CHECK(parseCgroupV2CpuMax("400000 100000\n") == 4.);
	CHECK(parseCgroupV2CpuMax("50000") == 0.5);
	CHECK(parseCgroupV2CpuMax("") == 0.);
	CHECK(parseCgroupV2CpuMax("abc def") == 0.);
	CHECK(parseCgroupV1Quota(-1, 100000) == 0.);
	CHECK(parseCgroupV1Quota(250000, 100000) == 2.5);
	CHECK(parseCgroupV1Quota(100000, 0) == 0.);
	
	CHECK(parseMemLimit("max\n") == 0);
	CHECK(parseMemLimit("9223372036854771712\n") == 0); // Cgroup v1 without limit
	CHECK(parseMemLimit("2147483648\n") == 2147483648ULL);
	CHECK(parseMemLimit("-1") == 0);
	CHECK(parseMemLimit("") == 0);
	
	CHECK(parseCacheSizeKiB("48K\n") == 48);
	CHECK(parseCacheSizeKiB("2048K") == 2048);
	CHECK(parseCacheSizeKiB("36M") == 36864);
	CHECK(parseCacheSizeKiB("32768") == 32);
	CHECK(parseCacheSizeKiB("x") == 0);
	
	CHECK(effectiveThreads(32, 0.) == 32);
	CHECK(effectiveThreads(32, 1.5) == 2);
	CHECK(effectiveThreads(4, 0.2) == 1);
	CHECK(effectiveThreads(4, 8.) == 4);
	CHECK(effectiveThreads(0, 0.) == 1);
	CHECK(effectiveThreads(0, 3.) == 3);
	CHECK(effectiveThreads(100000, 0.) == 65535);
	
	// Distribution of the worker threads over Windows processor groups.
	const auto countPerGroup([](const uint32_t workers, const std::vector<uint16_t> &groupSizes) {
		std::vector<uint32_t> counts(groupSizes.size(), 0);
		for (uint32_t i(0) ; i < workers ; i++) counts[groupForWorker(i, workers, groupSizes)]++;
		return counts;
	});
	CHECK((countPerGroup(128, {64, 64}) == std::vector<uint32_t>{64, 64}));
	CHECK((countPerGroup(96, {64, 32}) == std::vector<uint32_t>{64, 32}));
	CHECK((countPerGroup(48, {64, 64}) == std::vector<uint32_t>{24, 24}));
	CHECK((countPerGroup(192, {64, 64, 64}) == std::vector<uint32_t>{64, 64, 64}));
	CHECK((countPerGroup(224, {56, 56, 56, 56}) == std::vector<uint32_t>{56, 56, 56, 56}));
	CHECK((countPerGroup(30, {64, 32}) == std::vector<uint32_t>{20, 10}));
	CHECK((countPerGroup(7, {32}) == std::vector<uint32_t>{7}));
	CHECK(groupForWorker(3, 8, {}) == 0);

	// Windows processor groups: which logical processors the process may use.
	{
		const std::vector<uint16_t> two{64, 64}, uneven{64, 32};
		// Before Windows 11/Server 2022, default start (or start /node, which looks the same): every group, or the own group with Affinity = Off.
		GroupPolicy p(processorGroupPolicy(two, {1}, 64, false));
		CHECK(p.usable == 128 && p.usableOwnGroup == 64 && p.spread && !p.restricted && !p.note.empty());
		p = processorGroupPolicy(uneven, {1}, 32, false);
		CHECK(p.usable == 96 && p.usableOwnGroup == 32 && p.spread && !p.restricted);
		// Part of a group: an affinity mask, on any Windows.
		p = processorGroupPolicy(two, {0}, 8, false);
		CHECK(p.usable == 8 && p.restricted && !p.spread && p.usableOwnGroup == 0);
		p = processorGroupPolicy(two, {0}, 8, true);
		CHECK(p.usable == 8 && p.restricted && !p.spread);
		// Windows 11/Server 2022: default start, the process spans the groups and has no mask.
		p = processorGroupPolicy(two, {0, 1}, 0, true);
		CHECK(p.usable == 128 && p.spread && !p.restricted && p.usableOwnGroup == 0 && p.note.empty());
		// Windows 11/Server 2022: a whole single group was asked by the launcher (start /node), respected.
		p = processorGroupPolicy(two, {1}, 64, true);
		CHECK(p.usable == 64 && p.restricted && !p.spread);
		p = processorGroupPolicy(two, {1}, 0, true);
		CHECK(p.usable == 64 && p.restricted && !p.spread);
		// Some of the groups.
		p = processorGroupPolicy({64, 64, 64, 64}, {1, 3}, 0, true);
		CHECK(p.usable == 128 && p.restricted && !p.spread);
		// Unknown or invalid groups of the process: everything, as before.
		p = processorGroupPolicy(two, {}, 0, false);
		CHECK(p.usable == 128 && p.spread && !p.restricted && p.usableOwnGroup == 0);
		p = processorGroupPolicy(two, {5}, 64, true);
		CHECK(p.usable == 128 && p.spread && !p.restricted);
	}
	
	// Cgroup v2 inside a container (Cgroup namespace: the path is / and the limits are at the root).
	std::string root(scratch + "/v2container");
	writeFile(root, "cpu.max", "200000 100000\n");
	writeFile(root, "memory.max", "4294967296\n");
	CgroupLimits limits(readCgroupLimits(root, "0::/\n"));
	CHECK(limits.cpuQuota == 2.);
	CHECK(limits.memoryLimit == 4294967296ULL);
	// Cgroup v2 on a host: no files at the root, the limit of a parent slice applies, the smallest one wins.
	root = scratch + "/v2host";
	writeFile(root + "/system.slice", "cpu.max", "300000 100000\n");
	writeFile(root + "/system.slice", "memory.max", "max\n");
	writeFile(root + "/system.slice/miner.service", "cpu.max", "max 100000\n");
	writeFile(root + "/system.slice/miner.service", "memory.max", "1073741824\n");
	limits = readCgroupLimits(root, "0::/system.slice/miner.service\n");
	CHECK(limits.cpuQuota == 3.);
	CHECK(limits.memoryLimit == 1073741824ULL);
	limits = readCgroupLimits(root, "0::/user.slice/other\n"); // Nothing there
	CHECK(limits.cpuQuota == 0.);
	CHECK(limits.memoryLimit == 0);
	// Cgroup v2 without limits.
	root = scratch + "/v2nolimit";
	writeFile(root, "cpu.max", "max 100000\n");
	writeFile(root, "memory.max", "max\n");
	limits = readCgroupLimits(root, "0::/\n");
	CHECK(limits.cpuQuota == 0.);
	CHECK(limits.memoryLimit == 0);
	// Cgroup v1 inside a container.
	root = scratch + "/v1container";
	writeFile(root + "/cpu,cpuacct", "cpu.cfs_quota_us", "150000\n");
	writeFile(root + "/cpu,cpuacct", "cpu.cfs_period_us", "100000\n");
	writeFile(root + "/memory", "memory.limit_in_bytes", "536870912\n");
	const std::string procV1("12:memory:/\n7:cpu,cpuacct:/\n3:devices:/\n");
	limits = readCgroupLimits(root, procV1);
	CHECK(limits.cpuQuota == 1.5);
	CHECK(limits.memoryLimit == 536870912ULL);
	// Cgroup v1 without limits (quota -1, huge memory limit).
	root = scratch + "/v1nolimit";
	writeFile(root + "/cpu,cpuacct", "cpu.cfs_quota_us", "-1\n");
	writeFile(root + "/cpu,cpuacct", "cpu.cfs_period_us", "100000\n");
	writeFile(root + "/memory", "memory.limit_in_bytes", "9223372036854771712\n");
	limits = readCgroupLimits(root, procV1);
	CHECK(limits.cpuQuota == 0.);
	CHECK(limits.memoryLimit == 0);
	// No Cgroup file system at all.
	limits = readCgroupLimits(scratch + "/missing", "");
	CHECK(limits.cpuQuota == 0.);
	CHECK(limits.memoryLimit == 0);
	
	// Automatic Sieve Workers, measured optimums that must be kept (pool mining around Difficulty 1100, target of about 780 bits).
	CHECK(sieveWorkers28(32, 780.) == 14);
	CHECK(sieveWorkers28(8, 780.) == 4);
	CHECK(sieveWorkers28(96, 780.) == 41);
	
	// What was detected on this machine must at least be coherent.
	const Topology &t(topology());
	CHECK(t.usable >= 1);
	CHECK(t.logicalTotal >= t.usable);
	CHECK(defaultThreads() >= 1 && defaultThreads() <= t.usable);
	CHECK(!t.topologyQueryFailed);
	CHECK(t.usableOwnGroup == 0 || t.spreadOverGroups);
	const uint32_t threadsAuto(defaultThreads());
	setThreadPlacement(false); // On a machine with a single processor group, Affinity = Off must change nothing.
	CHECK(t.groups > 1 || (defaultThreads() == threadsAuto && threadPlacementDescription() == "Off"));
	setThreadPlacement(true);
	const Features &f(features());
	CHECK(!f.avx2 || f.avx);
	CHECK(!f.avx512ifma || f.avx512f);
	CHECK(!f.avx || f.osYmm);
	CHECK(!f.avx512f || f.osZmm);
	std::cout << report();
	std::cout << (failures == 0 ? "All tests passed" : "TESTS FAILED: " + std::to_string(failures)) << std::endl;
	return failures == 0 ? 0 : 1;
}
