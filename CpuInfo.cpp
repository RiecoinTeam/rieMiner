// (c) 2026 rieMiner contributors
// See CpuInfo.hpp. This file must be built for the baseline architecture (no -mavx...).
// CPUINFO_CHECK_LINUX_CODE and CPUINFO_CHECK_ANDROID_CODE only exist to compile the Linux or Android code with stub headers on other systems and find mistakes in it
// (tests/linuxstubs), they are never set for a real build.

#if defined(_WIN32) && !defined(CPUINFO_CHECK_LINUX_CODE) && !defined(CPUINFO_CHECK_ANDROID_CODE)
	#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0601 // Windows 7, for the processor group functions and GetLogicalProcessorInformationEx
		#undef _WIN32_WINNT
		#define _WIN32_WINNT 0x0601
	#endif
	#include <windows.h>
	#define CPUINFO_WINDOWS
#endif
#include "CpuInfo.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#if defined(__x86_64__) || defined(__i386__)
	#include <cpuid.h>
	#define CPUINFO_X86
#endif
#if ((defined(__linux__) && !defined(__ANDROID__)) || defined(CPUINFO_CHECK_LINUX_CODE)) && !defined(CPUINFO_CHECK_ANDROID_CODE)
	#include <cerrno>
	#include <sched.h>
	#include <sys/sysinfo.h>
	#include <unistd.h>
	#define CPUINFO_LINUX
#elif defined(__ANDROID__) || defined(CPUINFO_CHECK_ANDROID_CODE)
	#include <sys/sysinfo.h> // Only the memory is asked to the system there, as before
	#define CPUINFO_ANDROID
#endif

namespace CpuInfo {
// Pure functions

static std::string trimmed(const std::string &s) {
	const auto first(s.find_first_not_of(" \t\r\n"));
	if (first == std::string::npos) return "";
	const auto last(s.find_last_not_of(" \t\r\n"));
	return s.substr(first, last - first + 1);
}

// Parses a non negative integer made only of digits (and surrounding spaces). Returns false for anything else.
static bool parseUnsigned(const std::string &s, uint64_t &value) {
	const std::string t(trimmed(s));
	if (t.empty() || t.size() > 19) return false;
	value = 0;
	for (const char c : t) {
		if (c < '0' || c > '9') return false;
		value = 10ULL*value + static_cast<uint64_t>(c - '0');
	}
	return true;
}

std::vector<uint32_t> parseCpuListIds(const std::string &list) {
	std::vector<uint32_t> ids;
	std::stringstream ss(list);
	std::string range;
	while (std::getline(ss, range, ',')) {
		uint64_t first, last;
		const auto dash(range.find('-'));
		if (dash == std::string::npos) {
			if (!parseUnsigned(range, first)) continue;
			last = first;
		}
		else if (!parseUnsigned(range.substr(0, dash), first) || !parseUnsigned(range.substr(dash + 1), last))
			continue;
		if (last < first || last > 1048575ULL) continue;
		for (uint64_t i(first) ; i <= last ; i++)
			ids.push_back(static_cast<uint32_t>(i));
	}
	std::sort(ids.begin(), ids.end());
	ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
	return ids;
}

uint32_t parseCpuList(const std::string &list) {
	return static_cast<uint32_t>(parseCpuListIds(list).size());
}

double parseCgroupV1Quota(const int64_t quota, const int64_t period) {
	if (quota <= 0 || period <= 0) return 0.;
	return static_cast<double>(quota)/static_cast<double>(period);
}

double parseCgroupV2CpuMax(const std::string &content) {
	std::stringstream ss(content);
	std::string quotaStr, periodStr;
	if (!(ss >> quotaStr)) return 0.;
	if (quotaStr == "max") return 0.;
	uint64_t quota, period(100000ULL); // The period is 100000 if omitted
	if (!parseUnsigned(quotaStr, quota)) return 0.;
	if (ss >> periodStr) {
		if (!parseUnsigned(periodStr, period)) return 0.;
	}
	return parseCgroupV1Quota(static_cast<int64_t>(quota), static_cast<int64_t>(period));
}

uint64_t parseMemLimit(const std::string &content) {
	uint64_t limit;
	if (!parseUnsigned(content, limit)) return 0ULL; // "max", empty, negative...
	if (limit == 0ULL || limit >= (1ULL << 60)) return 0ULL; // Cgroup v1 reports a huge number (2^63 rounded down to the page size) when there is no limit
	return limit;
}

uint32_t parseCacheSizeKiB(const std::string &content) {
	const std::string t(trimmed(content));
	if (t.empty()) return 0;
	uint64_t value, factor(0ULL);
	std::string digits(t);
	const char unit(t.back());
	if (unit == 'K' || unit == 'k') {factor = 1ULL; digits.pop_back();}
	else if (unit == 'M' || unit == 'm') {factor = 1024ULL; digits.pop_back();}
	else if (unit == 'G' || unit == 'g') {factor = 1048576ULL; digits.pop_back();}
	if (!parseUnsigned(digits, value)) return 0;
	if (factor == 0ULL) value /= 1024ULL; // Bytes
	else value *= factor;
	return value > 4294967295ULL ? 0 : static_cast<uint32_t>(value);
}

uint32_t effectiveThreads(const uint32_t usable, const double quota) {
	uint64_t threads(usable);
	if (quota > 0.) {
		const double quotaThreads(std::ceil(quota));
		if (threads == 0 || quotaThreads < static_cast<double>(threads))
			threads = static_cast<uint64_t>(quotaThreads);
	}
	if (threads < 1) threads = 1;
	if (threads > 65535) threads = 65535;
	return static_cast<uint32_t>(threads);
}

uint32_t groupForWorker(const uint32_t workerIndex, const uint32_t workerCount, const std::vector<uint16_t> &groupSizes) {
	uint64_t total(0);
	for (const auto size : groupSizes) total += size;
	if (total == 0 || workerCount == 0) return 0;
	// The workers are spread evenly over the logical processors of all the groups: worker i takes the place i*total/workerCount.
	const uint64_t position((static_cast<uint64_t>(workerIndex % workerCount)*total)/workerCount);
	uint64_t end(0);
	for (uint32_t g(0) ; g < groupSizes.size() ; g++) {
		end += groupSizes[g];
		if (position < end) return g;
	}
	return static_cast<uint32_t>(groupSizes.size() - 1);
}

GroupPolicy processorGroupPolicy(const std::vector<uint16_t> &groupSizes, const std::vector<uint16_t> &processGroups, const uint32_t processMaskCount, const bool osSpreadsThreads) {
	GroupPolicy policy;
	uint32_t total(0);
	for (const auto size : groupSizes) total += size;
	bool validGroups(!processGroups.empty());
	for (const auto g : processGroups)
		validGroups = validGroups && g < groupSizes.size();
	if (validGroups && processGroups.size() == 1) {
		const uint32_t group(processGroups[0]), groupSize(groupSizes[group]);
		if (processMaskCount > 0 && processMaskCount < groupSize) { // A part of a group: always an explicit affinity mask.
			policy.usable = processMaskCount;
			policy.restricted = true;
			policy.source = "process affinity mask (processor group " + std::to_string(group) + ")";
		}
		else if (osSpreadsThreads) { // The whole group, on a system where a process uses every group by default: the launcher asked for it (start /node, job...).
			policy.usable = groupSize;
			policy.restricted = true;
			policy.source = "processor group " + std::to_string(group) + " only";
			policy.note = "The process was started in the processor group " + std::to_string(group) + " only, which is respected (set Threads to use more).";
		}
		else { // The whole group, on a system where this is also the default: use every group unless Affinity = Off.
			policy.usable = total;
			policy.usableOwnGroup = groupSize;
			policy.spread = true;
			policy.source = "all processor groups";
			policy.note = "The process is in the processor group " + std::to_string(group) + " (" + std::to_string(groupSize) + " logical processors), all the groups are used unless Affinity = Off.";
		}
	}
	else if (validGroups && processGroups.size() < groupSizes.size()) { // Some of the groups only.
		for (const auto g : processGroups) policy.usable += groupSizes[g];
		policy.restricted = true;
		policy.source = "processor groups of the process";
	}
	else {
		policy.usable = total;
		policy.spread = true;
		policy.source = "all processor groups";
	}
	return policy;
}

static bool readFile(const std::string &path, std::string &content) {
	std::ifstream file(path, std::ios::in | std::ios::binary);
	if (!file) return false;
	std::stringstream ss;
	ss << file.rdbuf();
	if (file.bad()) return false;
	content = ss.str();
	return true;
}

// Applies f to the given Cgroup directory and its ancestors up to the root (a limit set on a parent also applies to the children).
template <class F> static void forCgroupAndAncestors(const std::string &root, std::string path, F f) {
	while (!path.empty() && path.back() == '/') path.pop_back();
	if (path.find("..") != std::string::npos) path.clear(); // Path outside of the Cgroup namespace: only the root is visible.
	while (true) {
		f(root + path);
		if (path.empty()) break;
		const auto slash(path.find_last_of('/'));
		path = slash == std::string::npos ? "" : path.substr(0, slash);
	}
}

CgroupLimits readCgroupLimits(const std::string &cgroupRoot, const std::string &procSelfCgroup) {
	CgroupLimits limits;
	const auto addCpuQuota([&limits](const double quota) {
		if (quota > 0. && (limits.cpuQuota == 0. || quota < limits.cpuQuota)) limits.cpuQuota = quota;
	});
	const auto addMemoryLimit([&limits](const uint64_t limit) {
		if (limit > 0ULL && (limits.memoryLimit == 0ULL || limit < limits.memoryLimit)) limits.memoryLimit = limit;
	});
	// Lines of /proc/self/cgroup: "hierarchy-ID:controller-list:cgroup-path". Cgroup v2 has the single line "0::/path", Cgroup v1 one line per hierarchy such as "4:cpu,cpuacct:/path".
	// Inside a container (Cgroup namespace), the path is "/" and the limits are in the files at the root. If no line could be used, the root is looked at as well.
	std::string v2Path, v1CpuPath, v1CpuControllers, v1MemoryPath;
	bool hasV2(false), hasV1Cpu(false), hasV1Memory(false);
	std::stringstream ss(procSelfCgroup);
	std::string line;
	while (std::getline(ss, line)) {
		line = trimmed(line);
		const auto colon1(line.find(':'));
		if (colon1 == std::string::npos) continue;
		const auto colon2(line.find(':', colon1 + 1));
		if (colon2 == std::string::npos) continue;
		const std::string controllers(line.substr(colon1 + 1, colon2 - colon1 - 1)), path(line.substr(colon2 + 1));
		if (controllers.empty()) {
			hasV2 = true;
			v2Path = path;
			continue;
		}
		std::stringstream css(controllers);
		std::string controller;
		while (std::getline(css, controller, ',')) {
			if (controller == "cpu") {hasV1Cpu = true; v1CpuPath = path; v1CpuControllers = controllers;}
			else if (controller == "memory") {hasV1Memory = true; v1MemoryPath = path;}
		}
	}
	std::string content;
	// Cgroup v2 (unified hierarchy). The files do not exist in the root Cgroup of the host, which then means no limit.
	forCgroupAndAncestors(cgroupRoot, hasV2 ? v2Path : std::string(), [&](const std::string &directory) {
		if (readFile(directory + "/cpu.max", content)) addCpuQuota(parseCgroupV2CpuMax(content));
		if (readFile(directory + "/memory.max", content)) addMemoryLimit(parseMemLimit(content));
	});
	// Cgroup v1: one directory per hierarchy, usually named after its controllers ("cpu,cpuacct", with "cpu" being a link to it).
	std::vector<std::string> cpuRoots{cgroupRoot + "/cpu"};
	if (hasV1Cpu && v1CpuControllers != "cpu") cpuRoots.push_back(cgroupRoot + "/" + v1CpuControllers);
	for (const auto &cpuRoot : cpuRoots) {
		forCgroupAndAncestors(cpuRoot, hasV1Cpu ? v1CpuPath : std::string(), [&](const std::string &directory) {
			std::string quotaStr, periodStr;
			if (!readFile(directory + "/cpu.cfs_quota_us", quotaStr) || !readFile(directory + "/cpu.cfs_period_us", periodStr)) return;
			uint64_t quota, period;
			if (parseUnsigned(quotaStr, quota) && parseUnsigned(periodStr, period)) // The quota is -1 if there is no limit, which is not parsed
				addCpuQuota(parseCgroupV1Quota(static_cast<int64_t>(quota), static_cast<int64_t>(period)));
		});
	}
	forCgroupAndAncestors(cgroupRoot + "/memory", hasV1Memory ? v1MemoryPath : std::string(), [&](const std::string &directory) {
		if (readFile(directory + "/memory.limit_in_bytes", content)) addMemoryLimit(parseMemLimit(content));
	});
	return limits;
}

// Processor features

#ifdef CPUINFO_X86
static uint64_t readXcr0() {
	uint32_t eax, edx;
	__asm__ volatile(".byte 0x0f, 0x01, 0xd0" /* xgetbv */ : "=a"(eax), "=d"(edx) : "c"(0U));
	return (static_cast<uint64_t>(edx) << 32) | eax;
}
#endif

static Features detectFeatures() {
	Features f;
#ifdef CPUINFO_X86
	f.x86 = true;
	uint32_t eax(0U), ebx(0U), ecx(0U), edx(0U);
	const uint32_t maxLeaf(__get_cpuid_max(0U, nullptr)), maxExtendedLeaf(__get_cpuid_max(0x80000000U, nullptr));
	if (maxLeaf == 0U) return f;
	__cpuid(0U, eax, ebx, ecx, edx);
	char vendor[13];
	memcpy(vendor, &ebx, 4);
	memcpy(vendor + 4, &edx, 4);
	memcpy(vendor + 8, &ecx, 4);
	vendor[12] = '\0';
	f.vendor = vendor;
	if (maxExtendedLeaf >= 0x80000004U) { // Asking for the leaf 0x80000004 itself returns the end of the brand, which is zero for short names (seen with a Xeon Platinum 8573C).
		uint32_t brand[13];
		memset(brand, 0, sizeof(brand));
		__cpuid(0x80000002U, brand[0], brand[1], brand[2], brand[3]);
		__cpuid(0x80000003U, brand[4], brand[5], brand[6], brand[7]);
		__cpuid(0x80000004U, brand[8], brand[9], brand[10], brand[11]);
		char brandStr[52];
		memcpy(brandStr, brand, sizeof(brandStr));
		brandStr[48] = '\0';
		const std::string brandTrimmed(trimmed(brandStr));
		if (!brandTrimmed.empty()) f.brand = brandTrimmed;
	}
	__cpuid(1U, eax, ebx, ecx, edx);
	f.stepping = eax & 0xFU;
	f.family = (eax >> 8) & 0xFU;
	f.model = (eax >> 4) & 0xFU;
	if (f.family == 6U || f.family == 15U) f.model |= ((eax >> 16) & 0xFU) << 4;
	if (f.family == 15U) f.family += (eax >> 20) & 0xFFU;
	f.osxsave = (ecx & (1U << 27)) != 0U;
	f.cpuAvx = (ecx & (1U << 28)) != 0U;
	f.hypervisor = (ecx & (1U << 31)) != 0U;
	if (f.hypervisor) { // The leaves 0x400000xx are reserved for hypervisors, and are only meaningful with the bit above.
		uint32_t hvEax(0U), hvEbx(0U), hvEcx(0U), hvEdx(0U);
		__cpuid(0x40000000U, hvEax, hvEbx, hvEcx, hvEdx);
		char hvVendor[13];
		memcpy(hvVendor, &hvEbx, 4);
		memcpy(hvVendor + 4, &hvEcx, 4);
		memcpy(hvVendor + 8, &hvEdx, 4);
		hvVendor[12] = '\0';
		for (int i(0) ; i < 12 ; i++) {
			if (hvVendor[i] != '\0' && (hvVendor[i] < 32 || hvVendor[i] > 126)) hvVendor[i] = '?';
		}
		f.hypervisorVendor = trimmed(hvVendor);
	}
	// The registers of an instruction set extension can only be used if the operating system saves them when switching tasks, which it declares in XCR0:
	// bits 1 and 2 for the XMM and YMM registers (AVX, AVX2), and also bits 5 to 7 for the opmask and ZMM registers (AVX-512).
	if (f.osxsave) {
		const uint64_t xcr0(readXcr0());
		f.osYmm = (xcr0 & 0x6ULL) == 0x6ULL;
		f.osZmm = (xcr0 & 0xE6ULL) == 0xE6ULL;
	}
	bool cpuBmi2(false), cpuAdx(false), cpuCd(false), cpuDq(false), cpuBw(false), cpuVl(false), cpuIfma(false);
	if (maxLeaf >= 7U) {
		__cpuid_count(7U, 0U, eax, ebx, ecx, edx);
		f.cpuAvx2 = (ebx & (1U << 5)) != 0U;
		cpuBmi2 = (ebx & (1U << 8)) != 0U;
		f.cpuAvx512f = (ebx & (1U << 16)) != 0U;
		cpuDq = (ebx & (1U << 17)) != 0U;
		cpuAdx = (ebx & (1U << 19)) != 0U;
		cpuIfma = (ebx & (1U << 21)) != 0U;
		cpuCd = (ebx & (1U << 28)) != 0U;
		cpuBw = (ebx & (1U << 30)) != 0U;
		cpuVl = (ebx & (1U << 31)) != 0U;
		f.hybrid = (edx & (1U << 15)) != 0U;
	}
	f.avx = f.cpuAvx && f.osYmm;
	f.avx2 = f.cpuAvx2 && f.avx;
	f.bmi2 = cpuBmi2;
	f.adx = cpuAdx;
	f.avx512f = f.cpuAvx512f && f.osZmm;
	f.avx512cd = f.avx512f && cpuCd;
	f.avx512dq = f.avx512f && cpuDq;
	f.avx512bw = f.avx512f && cpuBw;
	f.avx512vl = f.avx512f && cpuVl;
	f.avx512ifma = f.avx512f && cpuIfma;
	// For testing: RIEMINER_CPUMASK=-avx512,-ifma,-avx2,-avx,-bmi2 makes the miner behave as if the processor did not have these features. Features can only be removed.
	const char* mask(std::getenv("RIEMINER_CPUMASK"));
	if (mask != nullptr) {
		std::stringstream ss(mask);
		std::string token;
		while (std::getline(ss, token, ',')) {
			token = trimmed(token);
			bool known(true);
			if (token == "-avx") f.avx = f.avx2 = f.avx512f = false;
			else if (token == "-avx2") f.avx2 = f.avx512f = false;
			else if (token == "-avx512") f.avx512f = false;
			else if (token == "-ifma") f.avx512ifma = false;
			else if (token == "-bmi2") f.bmi2 = false;
			else known = false;
			if (known) f.masked += (f.masked.empty() ? "" : ",") + token;
		}
		if (!f.avx512f)
			f.avx512cd = f.avx512dq = f.avx512bw = f.avx512vl = f.avx512ifma = false;
	}
#elif defined(__linux__)
	// Not x86 (Arm...): there is no CPUID instruction, the kernel exposes the identification in /proc/cpuinfo. Some kernels give a "model name",
	// Arm ones usually only the implementer and part numbers of the MIDR register, which are translated for the common server and board cores.
	std::ifstream cpuinfo("/proc/cpuinfo");
	std::string line, modelName;
	long implementer(-1), part(-1);
	while (std::getline(cpuinfo, line)) {
		const size_t colon(line.find(':'));
		if (colon == std::string::npos) continue;
		const std::string key(trimmed(line.substr(0, colon))), value(trimmed(line.substr(colon + 1)));
		if (key == "model name" && modelName.empty()) modelName = value;
		else if (key == "CPU implementer" && implementer < 0) implementer = std::strtol(value.c_str(), nullptr, 0);
		else if (key == "CPU part" && part < 0) part = std::strtol(value.c_str(), nullptr, 0);
	}
	if (implementer >= 0) {
		static const std::pair<long, const char*> implementers[] = {{0x41, "Arm"}, {0x42, "Broadcom"}, {0x43, "Cavium"}, {0x46, "Fujitsu"}, {0x48, "HiSilicon"}, {0x4e, "Nvidia"},
			{0x50, "Ampere"}, {0x51, "Qualcomm"}, {0x53, "Samsung"}, {0x61, "Apple"}, {0xc0, "Ampere"}};
		for (const auto &entry : implementers)
			if (entry.first == implementer) f.vendor = entry.second;
	}
	if (!modelName.empty())
		f.brand = modelName;
	else if (implementer >= 0 && part >= 0) {
		const char* name(nullptr);
		if (implementer == 0x41) {
			static const std::pair<long, const char*> parts[] = {{0xd03, "Cortex-A53"}, {0xd04, "Cortex-A35"}, {0xd05, "Cortex-A55"}, {0xd07, "Cortex-A57"}, {0xd08, "Cortex-A72"},
				{0xd09, "Cortex-A73"}, {0xd0a, "Cortex-A75"}, {0xd0b, "Cortex-A76"}, {0xd0c, "Neoverse-N1"}, {0xd0d, "Cortex-A77"}, {0xd40, "Neoverse-V1"}, {0xd41, "Cortex-A78"},
				{0xd44, "Cortex-X1"}, {0xd46, "Cortex-A510"}, {0xd47, "Cortex-A710"}, {0xd48, "Cortex-X2"}, {0xd49, "Neoverse-N2"}, {0xd4a, "Neoverse-E1"}, {0xd4d, "Cortex-A715"},
				{0xd4e, "Cortex-X3"}, {0xd4f, "Neoverse-V2"}, {0xd80, "Cortex-A520"}, {0xd81, "Cortex-A720"}, {0xd82, "Cortex-X4"}, {0xd84, "Neoverse-V3"}, {0xd8e, "Neoverse-N3"}};
			for (const auto &entry : parts)
				if (entry.first == part) name = entry.second;
		}
		else if (implementer == 0xc0) {
			if (part == 0xac3) name = "Ampere-1";
			else if (part == 0xac4) name = "Ampere-1a";
		}
		std::ostringstream oss;
		oss << (f.vendor == "Unknown" ? "Arm compatible" : f.vendor) << " ";
		if (name != nullptr) oss << name;
		else oss << "core, implementer 0x" << std::hex << implementer << " part 0x" << part;
		f.brand = oss.str();
	}
#endif
	return f;
}

const Features& features() {
	static const Features f(detectFeatures());
	return f;
}

// Topology

[[maybe_unused]] static void updateCache(CacheSizes &caches, const uint32_t level, const uint32_t sizeKiB) {
	if (level == 1) caches.l1dKiB = std::max(caches.l1dKiB, sizeKiB);
	else if (level == 2) caches.l2KiB = std::max(caches.l2KiB, sizeKiB);
	else if (level == 3) caches.l3KiB = std::max(caches.l3KiB, sizeKiB);
}

#if defined(CPUINFO_WINDOWS)
static uint32_t popCount(const KAFFINITY mask) {
	return static_cast<uint32_t>(__builtin_popcountll(static_cast<unsigned long long>(mask)));
}

// Build number of Windows (0 if unknown). RtlGetVersion is used as GetVersionEx answers according to the manifest of the program.
static uint32_t windowsBuild() {
	const HMODULE ntdll(GetModuleHandleA("ntdll.dll"));
	if (ntdll == nullptr) return 0;
	const FARPROC function(GetProcAddress(ntdll, "RtlGetVersion"));
	if (function == nullptr) return 0;
	typedef LONG (WINAPI *RtlGetVersionFunction)(OSVERSIONINFOW*);
	RtlGetVersionFunction rtlGetVersion;
	memcpy(&rtlGetVersion, &function, sizeof(rtlGetVersion));
	OSVERSIONINFOW version;
	memset(&version, 0, sizeof(version));
	version.dwOSVersionInfoSize = sizeof(version);
	if (rtlGetVersion(&version) != 0) return 0;
	return version.dwBuildNumber;
}

static void detectOsTopology(Topology &t) {
	MEMORYSTATUSEX statex;
	statex.dwLength = sizeof(statex);
	if (GlobalMemoryStatusEx(&statex) != 0)
		t.ramBytes = statex.ullTotalPhys;

	struct Core {WORD group; KAFFINITY mask; uint8_t efficiencyClass; bool smt;};
	struct Cache {WORD group; KAFFINITY mask; uint32_t level, sizeKiB;};
	std::vector<Core> cores;
	std::vector<Cache> caches;
	// The size of the answer can change between the two calls (processors added while running), so retry a few times.
	std::vector<uint64_t> buffer; // 64 bit entries for the alignment
	DWORD length(0);
	bool queried(false);
	for (int attempt(0) ; attempt < 4 && !queried ; attempt++) {
		length = 0;
		if (GetLogicalProcessorInformationEx(RelationAll, nullptr, &length) || GetLastError() != ERROR_INSUFFICIENT_BUFFER || length == 0) break;
		buffer.assign(length/8 + 1, 0ULL);
		queried = GetLogicalProcessorInformationEx(RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length) != 0;
		if (!queried && GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
	}
	if (queried) {
		const char *data(reinterpret_cast<const char*>(buffer.data()));
		DWORD offset(0);
		while (offset + 8 <= length) {
			const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *info(reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data + offset));
			if (info->Size == 0 || offset + info->Size > length) break;
			if (info->Relationship == RelationProcessorCore) {
				// The Efficiency Class is the second byte of the structure (Windows 10 and later, zero before). Older MinGW headers do not have the field.
				const uint8_t efficiencyClass(reinterpret_cast<const uint8_t*>(&info->Processor)[1]);
				for (WORD g(0) ; g < info->Processor.GroupCount ; g++)
					cores.push_back(Core{info->Processor.GroupMask[g].Group, info->Processor.GroupMask[g].Mask, efficiencyClass, (info->Processor.Flags & 1 /* LTP_PC_SMT */) != 0});
				t.physicalCores++;
			}
			else if (info->Relationship == RelationProcessorPackage)
				t.packages++;
			else if (info->Relationship == RelationNumaNode)
				t.numaNodes++;
			else if (info->Relationship == RelationCache) {
				if (info->Cache.Type == CacheData || info->Cache.Type == CacheUnified)
					caches.push_back(Cache{info->Cache.GroupMask.Group, info->Cache.GroupMask.Mask, info->Cache.Level, static_cast<uint32_t>(info->Cache.CacheSize/1024)});
			}
			else if (info->Relationship == RelationGroup) {
				for (WORD g(0) ; g < info->Group.ActiveGroupCount ; g++)
					t.groupSizes.push_back(info->Group.GroupInfo[g].ActiveProcessorCount);
			}
			offset += info->Size;
		}
	}
	if (t.groupSizes.empty()) {
		// The query failed or did not describe the groups: at least get their sizes, so that the processor count and the handling of the groups below stay coherent.
		t.topologyQueryFailed = true;
		const WORD groupCount(GetActiveProcessorGroupCount());
		for (WORD g(0) ; g < groupCount ; g++) {
			const DWORD size(GetActiveProcessorCount(g));
			if (size > 0) t.groupSizes.push_back(static_cast<uint16_t>(size));
			else {t.groupSizes.clear(); break;}
		}
	}

	uint8_t classMin(255), classMax(0);
	for (const auto &core : cores) {
		classMin = std::min(classMin, core.efficiencyClass);
		classMax = std::max(classMax, core.efficiencyClass);
	}
	const bool hybrid(!cores.empty() && classMin != classMax);
	// A core can be listed several times if it spans processor groups, so the P/E counts are only made for the usual case where it does not.
	if (hybrid && cores.size() == t.physicalCores) {
		for (const auto &core : cores) {
			if (core.efficiencyClass == classMax) {t.pCores++; t.pCoresSmt = t.pCoresSmt || core.smt;}
			else {t.eCores++; t.eCoresSmt = t.eCoresSmt || core.smt;}
		}
	}
	for (const auto &core : cores)
		t.smt = t.smt || core.smt;
	for (const auto &cache : caches) {
		bool forPCores(!hybrid);
		for (const auto &core : cores) {
			if (forPCores) break;
			forPCores = core.efficiencyClass == classMax && core.group == cache.group && (core.mask & cache.mask) != 0;
		}
		updateCache(forPCores ? t.caches : t.cachesECores, cache.level, cache.sizeKiB);
	}

	t.groups = t.groupSizes.empty() ? 1 : static_cast<uint32_t>(t.groupSizes.size());
	for (const auto size : t.groupSizes)
		t.logicalTotal += size;
	if (t.logicalTotal == 0)
		t.logicalTotal = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	t.osSpreadsThreads = windowsBuild() >= 20348; // Windows Server 2022 (20348) and Windows 11 (22000)

	// Logical processors that the process may use.
	DWORD_PTR processMask(0), systemMask(0);
	const bool haveMasks(GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask) != 0);
	if (t.groups <= 1) {
		if (haveMasks && processMask != 0) {
			t.usable = popCount(processMask);
			t.affinityRestricted = t.usable < t.logicalTotal;
			t.usableSource = t.affinityRestricted ? "process affinity mask" : "all logical processors";
		}
	}
	else {
		// Before Windows 11/Server 2022, a process starts in a single processor group and its threads only run in other groups if it is asked. Since then, the threads
		// use every group by default, the process is reported in several groups and its affinity mask is zero. See processorGroupPolicy for what is done in each case.
		std::vector<USHORT> groupNumbers(t.groups);
		USHORT groupCount(static_cast<USHORT>(std::min<size_t>(groupNumbers.size(), 65535)));
		std::vector<uint16_t> processGroups;
		if (GetProcessGroupAffinity(GetCurrentProcess(), &groupCount, groupNumbers.data()) != 0)
			processGroups.assign(groupNumbers.begin(), groupNumbers.begin() + std::min<size_t>(groupCount, groupNumbers.size()));
		const GroupPolicy policy(processorGroupPolicy(t.groupSizes, processGroups, haveMasks ? popCount(processMask) : 0, t.osSpreadsThreads));
		t.usable = policy.usable;
		t.usableOwnGroup = policy.usableOwnGroup;
		t.affinityRestricted = policy.restricted;
		t.spreadOverGroups = policy.spread;
		t.usableSource = policy.source;
		t.note = policy.note;
	}
	if (t.usable == 0) {
		t.usable = std::thread::hardware_concurrency();
		t.usableSource = "standard library";
	}
	if (t.logicalTotal == 0) t.logicalTotal = t.usable;
}

static void bindThreadToGroup(const uint32_t group) {
	// Get the mask of the group again rather than keeping it, the function is rarely called.
	DWORD length(0);
	GetLogicalProcessorInformationEx(RelationGroup, nullptr, &length);
	std::vector<uint64_t> buffer(length/8 + 1);
	if (length == 0 || !GetLogicalProcessorInformationEx(RelationGroup, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length))
		return;
	const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *info(reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()));
	if (info->Relationship != RelationGroup || group >= info->Group.ActiveGroupCount)
		return;
	GROUP_AFFINITY affinity;
	memset(&affinity, 0, sizeof(affinity));
	affinity.Group = static_cast<WORD>(group);
	affinity.Mask = info->Group.GroupInfo[group].ActiveProcessorMask;
	if (affinity.Mask != 0)
		SetThreadGroupAffinity(GetCurrentThread(), &affinity, nullptr); // On failure, the thread is left where it is.
}
#elif defined(CPUINFO_LINUX)
static const std::string sysCpu("/sys/devices/system/cpu");

// Number of logical processors in the affinity mask of the process (taskset, docker --cpuset-cpus...). 0 if unknown.
static uint32_t affinityCount() {
	for (int n(1024) ; n <= 1048576 ; n *= 4) { // The kernel refuses masks smaller than its own, so retry with larger ones (machines with more than 1024 logical processors).
		cpu_set_t *set(CPU_ALLOC(n));
		if (set == nullptr) return 0;
		const size_t size(CPU_ALLOC_SIZE(n));
		CPU_ZERO_S(size, set);
		if (sched_getaffinity(0, size, set) == 0) {
			const int count(CPU_COUNT_S(size, set));
			CPU_FREE(set);
			return count > 0 ? static_cast<uint32_t>(count) : 0;
		}
		const int error(errno);
		CPU_FREE(set);
		if (error != EINVAL) return 0;
	}
	return 0;
}

static CacheSizes readCaches(const uint32_t cpu) {
	CacheSizes caches;
	const std::string base(sysCpu + "/cpu" + std::to_string(cpu) + "/cache/index");
	for (int index(0) ; index < 16 ; index++) {
		std::string level, type, size;
		if (!readFile(base + std::to_string(index) + "/level", level)) break;
		if (!readFile(base + std::to_string(index) + "/type", type) || !readFile(base + std::to_string(index) + "/size", size)) continue;
		type = trimmed(type);
		if (type != "Data" && type != "Unified") continue;
		uint64_t levelValue;
		if (!parseUnsigned(level, levelValue)) continue;
		updateCache(caches, static_cast<uint32_t>(levelValue), parseCacheSizeKiB(size));
	}
	return caches;
}

static void detectOsTopology(Topology &t) {
	struct sysinfo si;
	if (sysinfo(&si) == 0)
		t.ramBytes = static_cast<uint64_t>(si.totalram)*static_cast<uint64_t>(si.mem_unit);

	// Online logical processors of the machine. Sysfs first: with some C libraries (Musl), sysconf counts the processors of the affinity mask instead.
	std::string content;
	if (readFile(sysCpu + "/online", content)) t.logicalTotal = parseCpuList(content);
	if (t.logicalTotal == 0) {
		const long online(sysconf(_SC_NPROCESSORS_ONLN));
		if (online > 0) t.logicalTotal = static_cast<uint32_t>(online);
	}
	t.usable = affinityCount();
	if (t.usable > 0) {
		t.affinityRestricted = t.logicalTotal > 0 && t.usable < t.logicalTotal;
		t.usableSource = t.affinityRestricted ? "affinity mask" : "all logical processors";
	}
	else {
		t.usable = t.logicalTotal > 0 ? t.logicalTotal : std::thread::hardware_concurrency();
		t.usableSource = "online processors";
	}
	if (t.logicalTotal == 0) t.logicalTotal = t.usable;

	// Limits of the control group (containers, systemd units).
	if (!readFile("/proc/self/cgroup", content)) content.clear();
	const CgroupLimits limits(readCgroupLimits("/sys/fs/cgroup", content));
	t.cpuQuota = limits.cpuQuota;
	t.ramLimitBytes = limits.memoryLimit;

	// The rest is informative only and comes from sysfs. Whatever cannot be read stays unknown (0).
	std::vector<uint32_t> cpus;
	if (readFile(sysCpu + "/online", content)) cpus = parseCpuListIds(content);
	std::set<std::pair<uint64_t, uint64_t>> cores; // (package, core)
	std::set<uint64_t> packages;
	const auto coreOf([&content](const uint32_t cpu, std::pair<uint64_t, uint64_t> &core) {
		const std::string base(sysCpu + "/cpu" + std::to_string(cpu) + "/topology/");
		if (!readFile(base + "physical_package_id", content) || !parseUnsigned(content, core.first)) return false;
		if (!readFile(base + "core_id", content) || !parseUnsigned(content, core.second)) return false;
		return true;
	});
	const auto hasSmt([&content](const uint32_t cpu) {
		return readFile(sysCpu + "/cpu" + std::to_string(cpu) + "/topology/thread_siblings_list", content) && parseCpuList(content) > 1;
	});
	for (const auto cpu : cpus) {
		std::pair<uint64_t, uint64_t> core;
		if (!coreOf(cpu, core)) continue;
		cores.insert(core);
		packages.insert(core.first);
		t.smt = t.smt || hasSmt(cpu);
	}
	t.physicalCores = static_cast<uint32_t>(cores.size());
	t.packages = static_cast<uint32_t>(packages.size());
	if (readFile("/sys/devices/system/node/online", content))
		t.numaNodes = parseCpuList(content);

	// Hybrid Intel processors: the kernel exposes the logical processors of the performance and efficiency cores as two devices.
	std::vector<uint32_t> pCpus, eCpus;
	if (readFile("/sys/devices/cpu_core/cpus", content)) pCpus = parseCpuListIds(content);
	if (readFile("/sys/devices/cpu_atom/cpus", content)) eCpus = parseCpuListIds(content);
	if (!pCpus.empty() && !eCpus.empty()) {
		std::set<std::pair<uint64_t, uint64_t>> pCores, eCores;
		for (const auto cpu : pCpus) {
			std::pair<uint64_t, uint64_t> core;
			if (coreOf(cpu, core)) pCores.insert(core);
			t.pCoresSmt = t.pCoresSmt || hasSmt(cpu);
		}
		for (const auto cpu : eCpus) {
			std::pair<uint64_t, uint64_t> core;
			if (coreOf(cpu, core)) eCores.insert(core);
			t.eCoresSmt = t.eCoresSmt || hasSmt(cpu);
		}
		t.pCores = static_cast<uint32_t>(pCores.size());
		t.eCores = static_cast<uint32_t>(eCores.size());
		t.caches = readCaches(pCpus[0]);
		t.cachesECores = readCaches(eCpus[0]);
	}
	else if (!cpus.empty())
		t.caches = readCaches(cpus[0]);
}
#else
static void detectOsTopology(Topology &t) {
#if defined(CPUINFO_ANDROID)
	struct sysinfo si;
	if (sysinfo(&si) == 0)
		t.ramBytes = static_cast<uint64_t>(si.totalram)*static_cast<uint64_t>(si.mem_unit);
#endif
	t.usable = std::thread::hardware_concurrency();
	t.logicalTotal = t.usable;
	t.usableSource = "standard library";
}
#endif

const Topology& topology() {
	static const Topology topology([]() {
		Topology t;
		detectOsTopology(t);
		return t;
	}());
	return topology;
}

uint64_t effectiveRam() {
	const Topology &t(topology());
	if (t.ramLimitBytes != 0ULL && (t.ramBytes == 0ULL || t.ramLimitBytes < t.ramBytes))
		return t.ramLimitBytes;
	return t.ramBytes;
}

// Thread placement

static std::atomic<bool> placementEnabled{true};

void setThreadPlacement(const bool enabled) {placementEnabled = enabled;}
bool threadPlacementEnabled() {return placementEnabled;}

// Before Windows 11/Server 2022, the threads stay in the processor group of the process if they are not bound to the other groups.
static bool keptInOwnGroup() {
	const Topology &t(topology());
	return !placementEnabled && t.spreadOverGroups && !t.osSpreadsThreads && t.usableOwnGroup > 0 && t.usableOwnGroup < t.usable;
}

uint32_t defaultThreads() {
	const Topology &t(topology());
	if (t.usable == 0 && t.cpuQuota <= 0.) return 0; // Unknown
	return effectiveThreads(keptInOwnGroup() ? t.usableOwnGroup : t.usable, t.cpuQuota);
}

std::string defaultThreadsSource() {
	const Topology &t(topology());
	const uint32_t usable(keptInOwnGroup() ? t.usableOwnGroup : t.usable);
	if (t.cpuQuota > 0. && effectiveThreads(usable, t.cpuQuota) < usable) return "cgroup";
	if (t.affinityRestricted) return "affinity";
	if (keptInOwnGroup()) return "primary processor group";
	return "auto";
}

void applyThreadPlacement(const uint32_t workerIndex, const uint32_t workerCount) {
#if defined(CPUINFO_WINDOWS)
	const Topology &t(topology());
	if (!placementEnabled || !t.spreadOverGroups || t.groupSizes.size() < 2) return;
	bindThreadToGroup(groupForWorker(workerIndex, workerCount, t.groupSizes));
#else
	(void) workerIndex;
	(void) workerCount;
#endif
}

std::string threadPlacementDescription() {
	if (!placementEnabled) return keptInOwnGroup() ? "Off (threads kept in the processor group of the process)" : "Off";
	const Topology &t(topology());
	if (t.spreadOverGroups && t.groupSizes.size() >= 2)
		return "Auto (threads distributed over " + std::to_string(t.groupSizes.size()) + " processor groups)";
	return "Auto (not bound)";
}

// Report

static std::string formattedBytes(const uint64_t bytes) {
	std::ostringstream oss;
	oss.setf(std::ios::fixed);
	oss.precision(1);
	if (bytes >= (1ULL << 40)) oss << static_cast<double>(bytes)/1099511627776. << " TiB";
	else if (bytes >= (1ULL << 30)) oss << static_cast<double>(bytes)/1073741824. << " GiB";
	else oss << static_cast<double>(bytes)/1048576. << " MiB";
	return oss.str();
}

static std::string formattedCaches(const CacheSizes &caches) {
	std::string str;
	const auto add([&str](const char* name, const uint32_t sizeKiB) {
		if (sizeKiB == 0) return;
		str += (str.empty() ? "" : ", ") + std::string(name) + " " + std::to_string(sizeKiB) + " KiB";
	});
	add("L1d", caches.l1dKiB);
	add("L2", caches.l2KiB);
	add("L3", caches.l3KiB);
	return str.empty() ? "unknown" : str;
}

std::string report() {
	const Features &f(features());
	const Topology &t(topology());
	std::ostringstream oss;
	oss << "CPU: " << f.brand;
	if (f.x86) {
		oss << " (" << f.vendor << " family " << f.family << " model 0x" << std::hex << std::uppercase << f.model << std::dec << " stepping " << f.stepping << ")";
		// Not "virtual machine": Windows itself runs under Hyper-V on physical machines when Memory Integrity (VBS), WSL2, the Sandbox or the Hyper-V role are enabled.
		if (f.hypervisor) oss << ", hypervisor present" << (f.hypervisorVendor.empty() ? "" : " (" + f.hypervisorVendor + ")");
	}
	if (t.packages > 0) oss << ", " << t.packages << (t.packages == 1 ? " package" : " packages");
	if (t.physicalCores > 0) oss << ", " << t.physicalCores << (t.physicalCores == 1 ? " core" : " cores");
	oss << ", " << t.logicalTotal << (t.logicalTotal == 1 ? " thread" : " threads") << "\n";

	oss << "Cores: ";
	if (t.pCores > 0 && t.eCores > 0)
		oss << t.pCores << " P" << (t.pCoresSmt ? " (SMT)" : "") << " + " << t.eCores << " E" << (t.eCoresSmt ? " (SMT)" : "");
	else if (t.physicalCores > 0)
		oss << t.physicalCores << (t.smt ? " (SMT)" : " (no SMT)") << (f.hybrid ? ", hybrid" : "");
	else
		oss << "unknown";
	oss << "; processor groups: " << t.groups << "; NUMA nodes: ";
	if (t.numaNodes > 0) oss << t.numaNodes;
	else oss << "unknown";
	if (t.topologyQueryFailed) oss << " (topology query failed, only the processor counts are known)";
	oss << "\n";

	oss << "Caches: " << formattedCaches(t.caches);
	if (t.cachesECores.l1dKiB != 0 || t.cachesECores.l2KiB != 0 || t.cachesECores.l3KiB != 0)
		oss << " (E cores: " << formattedCaches(t.cachesECores) << ")";
	oss << "\n";

	if (f.x86) {
		oss << "Features:";
		if (f.avx2) oss << " AVX2";
		else if (f.avx) oss << " AVX";
		else oss << " SSE2";
		if (f.bmi2) oss << " BMI2";
		if (f.adx) oss << " ADX";
		oss << "; AVX-512: ";
		if (f.avx512f) {
			oss << "F";
			if (f.avx512cd) oss << " CD";
			if (f.avx512dq) oss << " DQ";
			if (f.avx512bw) oss << " BW";
			if (f.avx512vl) oss << " VL";
			if (f.avx512ifma) oss << " IFMA";
		}
		else oss << "no";
		oss << "; OS state: YMM " << (f.osYmm ? "yes" : "no") << ", ZMM " << (f.osZmm ? "yes" : "no");
		if (!f.masked.empty()) oss << "; masked by RIEMINER_CPUMASK: " << f.masked;
		oss << "\n";
	}

	oss << "Usable CPUs: " << t.usable << " of " << t.logicalTotal << " (affinity: " << (t.affinityRestricted ? "restricted" : "none") << ", CPU quota: ";
	if (t.cpuQuota > 0.) oss << t.cpuQuota;
	else oss << "none";
	oss << "); RAM: " << (t.ramBytes > 0ULL ? formattedBytes(t.ramBytes) : "unknown") << " (limit: " << (t.ramLimitBytes > 0ULL ? formattedBytes(t.ramLimitBytes) : "none") << ")\n";
	if (!t.note.empty()) oss << t.note << "\n";
	return oss.str();
}
}
