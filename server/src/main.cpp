#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#include <time.h>
#include <atomic>
#include <exception>
#include <set>
#include <string>
#include <detect.h>
#include <system.h>
#include <argparse.h>
#include <json.h>
#include "server.h"
#include "main.h"

#if defined(CONF_FAMILY_UNIX)
	#include <signal.h>
	#include <unistd.h>
	#include <string.h>
#endif

#ifndef PRId64
	#define PRId64 "I64d"
#endif

// Signal handlers must only record the signal: dbg_msg() (vsnprintf/printf)
// is not async-signal-safe. Calling it from a handler that interrupts the
// same logging call deadlocks the process, so systemd SIGKILLs it after
// TimeoutStopSec and restarts it with no application log for the shutdown.
// The main thread logs the signal from normal context instead.
#if defined(CONF_FAMILY_UNIX)
static volatile sig_atomic_t gs_Running = 1;
static volatile sig_atomic_t gs_ReloadConfig = 0;
static volatile sig_atomic_t gs_ExitSignal = 0; // >0: signal number, -1: worker thread failed
static volatile sig_atomic_t gs_ReloadSignal = 0;
static volatile sig_atomic_t gs_FatalHandling = 0;
#else
static volatile int gs_Running = 1;
static volatile int gs_ReloadConfig = 0;
static volatile int gs_ExitSignal = 0;
static volatile int gs_ReloadSignal = 0;
static volatile int gs_FatalHandling = 0;
#endif

static void ExitFunc(int Signal)
{
	gs_Running = 0;
	gs_ExitSignal = Signal;
}

static void ReloadFunc(int Signal)
{
	gs_ReloadConfig = 1;
	gs_ReloadSignal = Signal;
}

#if defined(CONF_FAMILY_UNIX)
static void FatalFunc(int Signal)
{
	if(gs_FatalHandling)
		_exit(128 + Signal);
	gs_FatalHandling = 1;
	// Only write() is async-signal-safe here: a crash (segfault, assert,
	// std::terminate) must still leave a line in the journal for systemd
	// to restart from, instead of a bare "code=... signal=..." entry.
	const char *pName = "SIG???";
	switch(Signal)
	{
	case SIGSEGV: pName = "SIGSEGV"; break;
	case SIGABRT: pName = "SIGABRT"; break;
	case SIGBUS: pName = "SIGBUS"; break;
	case SIGFPE: pName = "SIGFPE"; break;
	case SIGILL: pName = "SIGILL"; break;
	case SIGSYS: pName = "SIGSYS"; break;
	}
	static const char aPrefix[] = "[sergate] Fatal signal ";
	write(STDERR_FILENO, aPrefix, sizeof(aPrefix) - 1);
	char aNumber[16];
	int NumberLen = 0;
	int Value = Signal;
	do
	{
		aNumber[NumberLen++] = (char)('0' + (Value % 10));
		Value /= 10;
	} while(Value > 0);
	for(int i = NumberLen - 1; i >= 0; i--)
		write(STDERR_FILENO, &aNumber[i], 1);
	static const char aSuffix[] = " (";
	write(STDERR_FILENO, aSuffix, sizeof(aSuffix) - 1);
	write(STDERR_FILENO, pName, strlen(pName));
	static const char aEnd[] = "): process dying, systemd will restart it\n";
	write(STDERR_FILENO, aEnd, sizeof(aEnd) - 1);
	struct sigaction Action;
	memset(&Action, 0, sizeof(Action));
	Action.sa_handler = SIG_DFL;
	sigemptyset(&Action.sa_mask);
	sigaction(Signal, &Action, 0);
	// The signal stays blocked while its handler runs; unblock it or
	// raise() below returns immediately and the _exit() fallback runs
	// instead of dying by the signal (no core dump, misleading status).
	sigset_t Set;
	sigemptyset(&Set);
	sigaddset(&Set, Signal);
	sigprocmask(SIG_UNBLOCK, &Set, 0);
	raise(Signal);
	_exit(128 + Signal);
}

static void InstallSignalHandlers()
{
	struct sigaction Action;
	memset(&Action, 0, sizeof(Action));
	sigemptyset(&Action.sa_mask);
	// No SA_RESTART: interrupted waits return promptly so the main loop
	// can observe the flags above and shut down before systemd kills us.
	Action.sa_handler = ExitFunc;
	sigaction(SIGINT, &Action, 0);
	sigaction(SIGTERM, &Action, 0);
	sigaction(SIGQUIT, &Action, 0);
	Action.sa_handler = ReloadFunc;
	sigaction(SIGHUP, &Action, 0);
	Action.sa_handler = FatalFunc;
	sigaction(SIGSEGV, &Action, 0);
	sigaction(SIGABRT, &Action, 0);
	sigaction(SIGBUS, &Action, 0);
	sigaction(SIGFPE, &Action, 0);
	sigaction(SIGILL, &Action, 0);
	sigaction(SIGSYS, &Action, 0);
	Action.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &Action, 0);
}
#endif

static void TerminateFunc()
{
	// Backstop for uncaught exceptions escaping a thread (worker threads
	// catch their own). Log from normal context, then abort so the fatal
	// signal handler records the crash before systemd restarts us.
	try
	{
		std::rethrow_exception(std::current_exception());
	}
	catch(const std::exception &e)
	{
		dbg_msg("main", "std::terminate called: uncaught exception: %s", e.what());
	}
	catch(...)
	{
		dbg_msg("main", "std::terminate called: uncaught non-std exception.");
	}
	std::abort();
}

CConfig::CConfig()
{
	// Initialize to default values
	m_Verbose = false; // -v, --verbose
	str_copy(m_aConfigFile, "config.json", sizeof(m_aConfigFile)); // -c, --config
	m_aEnvFile[0] = 0; // -e, --env (auto-discovered if unset)
	str_copy(m_aWebDir, "../status/", sizeof(m_aWebDir)); // -d, --web-dir
	str_copy(m_aTemplateFile, "template.html", sizeof(m_aTemplateFile));
	str_copy(m_aJSONFile, "json/stats.json", sizeof(m_aJSONFile));
	str_copy(m_aHistoryFile, "json/history.json", sizeof(m_aHistoryFile));
	str_copy(m_aBindAddr, "", sizeof(m_aBindAddr)); // -b, --bind
	m_Port = 35601; // -p, --port
}


/* Env files (KEY=VALUE lines, "#" comments, optional "export" prefix,
   quoted values, no shell expansion) supply configuration without editing
   executables or config.json. A real process environment variable always
   wins over the file; on SIGHUP reload only keys that came from the file
   are refreshed from it, so a rotated password in the file takes effect
   without clobbering variables exported by the launcher. */
static std::set<std::string> gs_FileEnvKeys;

static bool env_is_key_char(char C, bool First)
{
	return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || C == '_'
		|| (!First && C >= '0' && C <= '9');
}

static void env_trim(char *pStr)
{
	char *pEnd = pStr + strlen(pStr);
	while(pEnd > pStr && (pEnd[-1] == ' ' || pEnd[-1] == '\t' || pEnd[-1] == '\r'))
		*--pEnd = 0;
	char *pStart = pStr;
	while(*pStart == ' ' || *pStart == '\t')
		++pStart;
	if(pStart != pStr)
		mem_move(pStr, pStart, strlen(pStart) + 1);
}

static int LoadEnvFile(const char *pPath, bool Reload)
{
	if(!pPath || !*pPath)
		return 1;
	IOHANDLE File = io_open(pPath, IOFLAG_READ);
	if(!File)
		return 1;
	int FileSize = (int)io_length(File);
	char *pData = (char *)mem_alloc(FileSize + 1, 1);
	if(!pData)
	{
		io_close(File);
		return 1;
	}
	if(io_read(File, pData, FileSize) != (unsigned)FileSize)
	{
		io_close(File);
		mem_free(pData);
		return 1;
	}
	pData[FileSize] = 0;
	io_close(File);

	char *pLine = pData;
	while(*pLine)
	{
		char *pEnd = strchr(pLine, '\n');
		if(pEnd)
			*pEnd = 0;
		char *pNext = pEnd ? pEnd + 1 : pLine + strlen(pLine);
		env_trim(pLine);
		if(pLine[0] && pLine[0] != '#')
		{
			if(strncmp(pLine, "export ", 7) == 0)
				mem_move(pLine, pLine + 7, strlen(pLine + 7) + 1);
			char *pEq = strchr(pLine, '=');
			if(pEq && pEq > pLine && pEq[-1] != ' ')
			{
				*pEq = 0;
				bool bValid = true;
				for(int i = 0; pLine[i]; i++)
				{
					if(!env_is_key_char(pLine[i], i == 0))
					{
						bValid = false;
						break;
					}
				}
				if(bValid)
				{
					char *pValue = pEq + 1;
					env_trim(pValue);
					int vlen = (int)strlen(pValue);
					if(vlen >= 2 && pValue[0] == pValue[vlen - 1]
						&& (pValue[0] == '"' || pValue[0] == '\''))
					{
						mem_move(pValue, pValue + 1, vlen - 1);
						pValue[vlen - 2] = 0;
					}
					const bool bFromFile = gs_FileEnvKeys.count(pLine) != 0;
					const bool bAlreadySet = getenv(pLine) != 0;
					if(!Reload && !bAlreadySet)
					{
						if(setenv(pLine, pValue, 1) == 0)
							gs_FileEnvKeys.insert(pLine);
					}
					else if(Reload && bFromFile)
					{
						if(setenv(pLine, pValue, 1) == 0)
							gs_FileEnvKeys.insert(pLine);
					}
					else if(Reload && !bAlreadySet)
					{
						if(setenv(pLine, pValue, 1) == 0)
							gs_FileEnvKeys.insert(pLine);
					}
				}
			}
		}
		pLine = pNext;
	}
	mem_free(pData);
	return 0;
}

static bool env_file_exists(const char *pPath)
{
	IOHANDLE File = io_open(pPath, IOFLAG_READ);
	if(!File)
		return false;
	io_close(File);
	return true;
}

/* Auto-discovered env file: server.env next to the config file, else
   ./server.env. Returns "" when neither exists. */
static const char *ResolveAutoEnvFile(const char *pConfigFile)
{
	static char aPath[1024];
	const char *pSlash = strrchr(pConfigFile, '/');
	if(pSlash)
	{
		str_format(aPath, sizeof(aPath), "%.*s/server.env", (int)(pSlash - pConfigFile), pConfigFile);
		if(env_file_exists(aPath))
			return aPath;
	}
	str_copy(aPath, "server.env", sizeof(aPath));
	if(env_file_exists(aPath))
		return aPath;
	aPath[0] = 0;
	return aPath;
}

static bool env_truthy(const char *pValue)
{
	return pValue && (str_comp_nocase(pValue, "1") == 0
		|| str_comp_nocase(pValue, "true") == 0
		|| str_comp_nocase(pValue, "yes") == 0
		|| str_comp_nocase(pValue, "on") == 0);
}

CMain::CMain(CConfig Config) : m_Config(Config)
{
	mem_zero(m_aClients, sizeof(m_aClients));
	for(int i = 0; i < NET_MAX_CLIENTS; i++)
		m_aClients[i].m_ClientNetID = -1;
}

CMain::CClient *CMain::ClientNet(int ClientNetID)
{
	if(ClientNetID < 0 || ClientNetID >= NET_MAX_CLIENTS)
		return 0;

	for(int i = 0; i < NET_MAX_CLIENTS; i++)
	{
		if(Client(i)->m_ClientNetID == ClientNetID)
			return Client(i);
	}

	return 0;
}

int CMain::ClientNetToClient(int ClientNetID)
{
	if(ClientNetID < 0 || ClientNetID >= NET_MAX_CLIENTS)
		return -1;

	for(int i = 0; i < NET_MAX_CLIENTS; i++)
	{
		if(Client(i)->m_ClientNetID == ClientNetID)
			return i;
	}

	return -1;
}

void CMain::OnNewClient(int ClientNetID, int ClientID)
{
	std::lock_guard<std::recursive_mutex> Lock(m_ClientsMutex);
	dbg_msg("main", "OnNewClient(ncid=%d, cid=%d)", ClientNetID, ClientID);
	Client(ClientID)->m_ClientNetID = ClientNetID;
	Client(ClientID)->m_ClientNetType = m_Server.Network()->ClientAddr(ClientNetID)->type;
	Client(ClientID)->m_TimeConnected = time_get();
	Client(ClientID)->m_Connected = true;

	if(Client(ClientID)->m_ClientNetType == NETTYPE_IPV4)
		Client(ClientID)->m_Stats.m_Online4 = true;
	else if(Client(ClientID)->m_ClientNetType == NETTYPE_IPV6)
		Client(ClientID)->m_Stats.m_Online6 = true;
}

void CMain::OnDelClient(int ClientNetID)
{
	std::lock_guard<std::recursive_mutex> Lock(m_ClientsMutex);
	int ClientID = ClientNetToClient(ClientNetID);
	dbg_msg("main", "OnDelClient(ncid=%d, cid=%d)", ClientNetID, ClientID);
	if(ClientID >= 0 && ClientID < NET_MAX_CLIENTS)
	{
		Client(ClientID)->m_Connected = false;
		Client(ClientID)->m_ClientNetID = -1;
		Client(ClientID)->m_ClientNetType = NETTYPE_INVALID;
		mem_zero(&Client(ClientID)->m_Stats, sizeof(CClient::CStats));
	}
}


static bool json_get_int64(const json_value &Value, int64_t *pOut)
{
	if(Value.type == json_integer)
	{
		*pOut = Value.u.integer;
		return true;
	}
	if(Value.type == json_double)
	{
		*pOut = (int64_t)Value.u.dbl;
		return true;
	}
	return false;
}

static bool json_get_double(const json_value &Value, double *pOut)
{
	if(Value.type == json_double)
	{
		*pOut = Value.u.dbl;
		return true;
	}
	if(Value.type == json_integer)
	{
		*pOut = (double)Value.u.integer;
		return true;
	}
	return false;
}

static bool json_get_bool(const json_value &Value, bool *pOut)
{
	if(Value.type != json_boolean)
		return false;
	*pOut = Value.u.boolean != 0;
	return true;
}

/* 24h history: updates are folded into one sample per minute (averages of
   CPU percent and of the network rx/tx rates reported by the client). The
   ring keeps at most CClient::HISTORY_MAX_SAMPLES entries. Callers hold
   the clients mutex. */
static void HistoryPush(CMain::CClient *pClient, const CMain::CClient::CHistorySample &Sample)
{
	CMain::CClient::CHistory *pHistory = &pClient->m_History;
	if(pHistory->m_Count > 0)
	{
		const CMain::CClient::CHistorySample &Last =
			pHistory->m_aSamples[(pHistory->m_Head + pHistory->m_Count - 1) % CMain::CClient::HISTORY_MAX_SAMPLES];
		if(Last.m_Time == Sample.m_Time) // e.g. a bucket restored from disk
		{
			pHistory->m_aSamples[(pHistory->m_Head + pHistory->m_Count - 1) % CMain::CClient::HISTORY_MAX_SAMPLES] = Sample;
			return;
		}
	}
	int Slot = (pHistory->m_Head + pHistory->m_Count) % CMain::CClient::HISTORY_MAX_SAMPLES;
	pHistory->m_aSamples[Slot] = Sample;
	if(pHistory->m_Count < CMain::CClient::HISTORY_MAX_SAMPLES)
		++pHistory->m_Count;
	else
		pHistory->m_Head = (Slot + 1) % CMain::CClient::HISTORY_MAX_SAMPLES;
	pHistory->m_Dirty = true;
}

static void HistoryFinalizeBucket(CMain::CClient *pClient)
{
	CMain::CClient::CHistory *pHistory = &pClient->m_History;
	if(pHistory->m_BucketTime == 0 || pHistory->m_BucketCount <= 0)
		return;
	CMain::CClient::CHistorySample Sample;
	Sample.m_Time = pHistory->m_BucketTime;
	Sample.m_Cpu = pHistory->m_CpuSum / pHistory->m_BucketCount;
	Sample.m_NetworkRx = pHistory->m_RxSum / pHistory->m_BucketCount;
	Sample.m_NetworkTx = pHistory->m_TxSum / pHistory->m_BucketCount;
	Sample.m_Delay = pHistory->m_DelayCount > 0 ? pHistory->m_DelaySum / pHistory->m_DelayCount : -1;
	pHistory->m_BucketTime = 0;
	pHistory->m_CpuSum = 0;
	pHistory->m_RxSum = 0;
	pHistory->m_TxSum = 0;
	pHistory->m_DelaySum = 0;
	pHistory->m_DelayCount = 0;
	pHistory->m_BucketCount = 0;
	HistoryPush(pClient, Sample);
}

static void HistoryPrune(CMain::CClient *pClient, int64_t Now)
{
	CMain::CClient::CHistory *pHistory = &pClient->m_History;
	while(pHistory->m_Count > 0
		&& pHistory->m_aSamples[pHistory->m_Head].m_Time < Now - CMain::CClient::HISTORY_WINDOW_SEC)
	{
		pHistory->m_Head = (pHistory->m_Head + 1) % CMain::CClient::HISTORY_MAX_SAMPLES;
		--pHistory->m_Count;
	}
}

static void HistoryRecord(CMain::CClient *pClient, double Cpu, int64_t Rx, int64_t Tx, int64_t Delay)
{
	CMain::CClient::CHistory *pHistory = &pClient->m_History;
	int64_t Now = (int64_t)time(0);
	int64_t Bucket = Now - Now % CMain::CClient::HISTORY_BUCKET_SEC;
	if(pHistory->m_BucketTime != Bucket)
	{
		HistoryFinalizeBucket(pClient);
		HistoryPrune(pClient, Now);
		pHistory->m_BucketTime = Bucket;
		pHistory->m_CpuSum = 0;
		pHistory->m_RxSum = 0;
		pHistory->m_TxSum = 0;
		pHistory->m_DelaySum = 0;
		pHistory->m_DelayCount = 0;
		pHistory->m_BucketCount = 0;
	}
	if(Cpu >= 0)
		pHistory->m_CpuSum += Cpu;
	if(Rx >= 0)
		pHistory->m_RxSum += Rx;
	if(Tx >= 0)
		pHistory->m_TxSum += Tx;
	if(Delay >= 0)
	{
		pHistory->m_DelaySum += Delay;
		++pHistory->m_DelayCount;
	}
	++pHistory->m_BucketCount;
}

/* Sample Index counts finalized samples first, then the open bucket. */
static bool HistorySampleAt(CMain::CClient *pClient, int Index, CMain::CClient::CHistorySample *pOut)
{
	CMain::CClient::CHistory *pHistory = &pClient->m_History;
	if(Index < pHistory->m_Count)
	{
		*pOut = pHistory->m_aSamples[(pHistory->m_Head + Index) % CMain::CClient::HISTORY_MAX_SAMPLES];
		return true;
	}
	if(Index == pHistory->m_Count && pHistory->m_BucketTime != 0 && pHistory->m_BucketCount > 0)
	{
		pOut->m_Time = pHistory->m_BucketTime;
		pOut->m_Cpu = pHistory->m_CpuSum / pHistory->m_BucketCount;
		pOut->m_NetworkRx = pHistory->m_RxSum / pHistory->m_BucketCount;
		pOut->m_NetworkTx = pHistory->m_TxSum / pHistory->m_BucketCount;
		pOut->m_Delay = pHistory->m_DelayCount > 0 ? pHistory->m_DelaySum / pHistory->m_DelayCount : -1;
		return true;
	}
	return false;
}

static void HistoryStatsEmitGroup(CMain::CClient::CHistorySample *pOut, int *pCount, int MaxOut,
	int64_t GroupTime, double CpuSum, int64_t RxSum, int64_t TxSum,
	int64_t DelaySum, int DelayCount, int GroupCount)
{
	if(GroupCount <= 0 || *pCount >= MaxOut)
		return;
	CMain::CClient::CHistorySample Sample;
	Sample.m_Time = GroupTime;
	Sample.m_Cpu = CpuSum / GroupCount;
	Sample.m_NetworkRx = RxSum / GroupCount;
	Sample.m_NetworkTx = TxSum / GroupCount;
	Sample.m_Delay = DelayCount > 0 ? DelaySum / DelayCount : -1;
	pOut[(*pCount)++] = Sample;
}

/* Build the samples published in a server's sample file: finalized samples from the
   last HISTORY_STATS_RECENT_SEC stay at 1-minute resolution, older ones
   are averaged into HISTORY_STATS_COARSE_BUCKET_SEC buckets, and the
   open minute bucket is appended last. This keeps stats.json to at most
   HISTORY_STATS_MAX_SAMPLES entries per sample file instead of 1440, while
   the internal ring and history.json keep full 1-minute resolution. */
static int HistoryBuildStatsSamples(CMain::CClient *pClient, int64_t Now,
	CMain::CClient::CHistorySample *pOut, int MaxOut)
{
	CMain::CClient::CHistory *pHistory = &pClient->m_History;
	int64_t Cutoff = Now - CMain::CClient::HISTORY_STATS_RECENT_SEC;
	int Count = 0;
	bool bGroupOpen = false;
	int64_t GroupTime = 0;
	double CpuSum = 0;
	int64_t RxSum = 0;
	int64_t TxSum = 0;
	int64_t DelaySum = 0;
	int DelayCount = 0;
	int GroupCount = 0;
	for(int i = 0; i < pHistory->m_Count; i++)
	{
		CMain::CClient::CHistorySample Sample =
			pHistory->m_aSamples[(pHistory->m_Head + i) % CMain::CClient::HISTORY_MAX_SAMPLES];
		if(Sample.m_Time >= Cutoff)
		{
			HistoryStatsEmitGroup(pOut, &Count, MaxOut, GroupTime, CpuSum, RxSum, TxSum, DelaySum, DelayCount, GroupCount);
			bGroupOpen = false;
			GroupCount = 0;
			if(Count < MaxOut)
				pOut[Count++] = Sample;
			continue;
		}
		int64_t Bucket = Sample.m_Time - Sample.m_Time % CMain::CClient::HISTORY_STATS_COARSE_BUCKET_SEC;
		if(!bGroupOpen || Bucket != GroupTime)
		{
			HistoryStatsEmitGroup(pOut, &Count, MaxOut, GroupTime, CpuSum, RxSum, TxSum, DelaySum, DelayCount, GroupCount);
			bGroupOpen = true;
			GroupTime = Bucket;
			CpuSum = 0;
			RxSum = 0;
			TxSum = 0;
			DelaySum = 0;
			DelayCount = 0;
			GroupCount = 0;
		}
		CpuSum += Sample.m_Cpu;
		RxSum += Sample.m_NetworkRx;
		TxSum += Sample.m_NetworkTx;
		if(Sample.m_Delay >= 0)
		{
			DelaySum += Sample.m_Delay;
			++DelayCount;
		}
		++GroupCount;
	}
	HistoryStatsEmitGroup(pOut, &Count, MaxOut, GroupTime, CpuSum, RxSum, TxSum, DelaySum, DelayCount, GroupCount);
	CMain::CClient::CHistorySample OpenSample;
	if(Count < MaxOut && HistorySampleAt(pClient, pHistory->m_Count, &OpenSample))
		pOut[Count++] = OpenSample;
	return Count;
}

/* Sample files live next to stats.json as history-<username>.json. The
   username is sanitized so it can never escape that directory. Returns
   false for usernames that reduce to nothing, "." or "..". */
static bool json_history_base(const char *pUsername, char *pOut, int OutSize)
{
	int Index = 0;
	if(OutSize <= 0)
		return false;
	pOut[0] = 0;
	for(const unsigned char *p = (const unsigned char *)pUsername; *p; p++)
	{
		bool bKeep = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
			|| (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-';
		if(Index + 1 >= OutSize)
			break;
		pOut[Index++] = bKeep ? (char)*p : '_';
	}
	pOut[Index] = 0;
	return Index > 0 && str_comp(pOut, ".") != 0 && str_comp(pOut, "..") != 0;
}

static void HistorySamplePaths(const CConfig *pConfig, const char *pUsername,
	char *pPath, int PathSize, char *pUrl, int UrlSize)
{
	char aBase[128];
	if(!json_history_base(pUsername, aBase, sizeof(aBase)))
	{
		pPath[0] = 0;
		pUrl[0] = 0;
		return;
	}
	// On-disk path: in the same directory as stats.json.
	const char *pSlash = strrchr(pConfig->m_aJSONFile, '/');
	if(pSlash)
		str_format(pPath, PathSize, "%.*s/history-%s.json", (int)(pSlash - pConfig->m_aJSONFile), pConfig->m_aJSONFile, aBase);
	else
		str_format(pPath, PathSize, "history-%s.json", aBase);
	// URL the frontend fetches: stats.json relative to the web directory.
	const char *pRelative = pConfig->m_aJSONFile;
	int WebDirLen = (int)strlen(pConfig->m_aWebDir);
	if(WebDirLen > 0 && strncmp(pRelative, pConfig->m_aWebDir, WebDirLen) == 0)
		pRelative += WebDirLen;
	const char *pRelSlash = strrchr(pRelative, '/');
	if(pRelSlash)
		str_format(pUrl, UrlSize, "%.*s/history-%s.json", (int)(pRelSlash - pRelative), pRelative, aBase);
	else
		str_format(pUrl, UrlSize, "history-%s.json", aBase);
}

static void json_copy_string(char *pDst, int DstSize, const json_value &Value)
{
	if(DstSize <= 0)
		return;
	if(Value.type == json_string && Value.u.string.ptr)
		str_copy(pDst, Value.u.string.ptr, DstSize);
	else
		pDst[0] = 0;
}

static void json_escape(char *pDst, int DstSize, const char *pSrc)
{
	int DstIndex = 0;
	if(DstSize <= 0)
		return;
	pDst[0] = 0;
	if(!pSrc)
		return;
	for(const unsigned char *p = (const unsigned char *)pSrc; *p; p++)
	{
		const char *pEscape = 0;
		char aTmp[8];
		switch(*p)
		{
			case '"': pEscape = "\\\""; break;
			case '\\': pEscape = "\\\\"; break;
			case '\n': pEscape = "\\n"; break;
			case '\r': pEscape = "\\r"; break;
			case '\t': pEscape = "\\t"; break;
			case '\b': pEscape = "\\b"; break;
			case '\f': pEscape = "\\f"; break;
			default:
				if(*p < 0x20)
				{
					str_format(aTmp, sizeof(aTmp), "\\u%04x", *p);
					pEscape = aTmp;
				}
				break;
		}
		if(pEscape)
		{
			int Len = (int)strlen(pEscape);
			if(DstIndex + Len >= DstSize)
				break;
			mem_copy(pDst + DstIndex, pEscape, Len);
			DstIndex += Len;
		}
		else
		{
			if(DstIndex + 1 >= DstSize)
				break;
			pDst[DstIndex++] = (char)*p;
		}
	}
	pDst[DstIndex] = 0;
}

int CMain::HandleMessage(int ClientNetID, char *pMessage)
{
	std::lock_guard<std::recursive_mutex> Lock(m_ClientsMutex);
	CClient *pClient = ClientNet(ClientNetID);
	if(!pClient)
		return true;

	if(str_comp_num(pMessage, "update", sizeof("update")-1) == 0
		&& (pMessage[sizeof("update")-1] == 0 || pMessage[sizeof("update")-1] == ' ' || pMessage[sizeof("update")-1] == '\t'))
	{
		char *pData = str_skip_whitespaces(&pMessage[sizeof("update")-1]);

		// parse json data
		json_settings JsonSettings;
		mem_zero(&JsonSettings, sizeof(JsonSettings));
		char aError[256];
		json_value *pJsonData = json_parse_ex(&JsonSettings, pData, strlen(pData), aError);
		if(!pJsonData)
		{
			dbg_msg("main", "JSON Error: %s", aError);
			if(pClient->m_Stats.m_Pong)
				m_Server.Network()->Send(ClientNetID, "1");
			return 1;
		}

		// extract data, ignoring fields with the wrong JSON type
		const json_value &rStart = (*pJsonData);
		int64_t ValueInt;
		double ValueDouble;
		bool ValueBool;
		pClient->m_Stats.m_Delay = -1;
		if(json_get_int64(rStart["uptime"], &ValueInt))
			pClient->m_Stats.m_Uptime = ValueInt;
		if(json_get_double(rStart["load"], &ValueDouble))
			pClient->m_Stats.m_Load = ValueDouble;
		if(json_get_int64(rStart["network_rx"], &ValueInt))
			pClient->m_Stats.m_NetworkRx = ValueInt;
		if(json_get_int64(rStart["network_tx"], &ValueInt))
			pClient->m_Stats.m_NetworkTx = ValueInt;
		if(json_get_int64(rStart["network_in"], &ValueInt))
			pClient->m_Stats.m_NetworkIn = ValueInt;
		if(json_get_int64(rStart["network_out"], &ValueInt))
			pClient->m_Stats.m_NetworkOut = ValueInt;
		if(json_get_int64(rStart["traffic_rst_day"], &ValueInt))
			pClient->m_Stats.m_TrafficRstDay = ValueInt;
		if(json_get_int64(rStart["memory_total"], &ValueInt))
			pClient->m_Stats.m_MemTotal = ValueInt;
		if(json_get_int64(rStart["memory_used"], &ValueInt))
			pClient->m_Stats.m_MemUsed = ValueInt;
		if(json_get_int64(rStart["swap_total"], &ValueInt))
			pClient->m_Stats.m_SwapTotal = ValueInt;
		if(json_get_int64(rStart["swap_used"], &ValueInt))
			pClient->m_Stats.m_SwapUsed = ValueInt;
		if(json_get_int64(rStart["hdd_total"], &ValueInt))
			pClient->m_Stats.m_HDDTotal = ValueInt;
		if(json_get_int64(rStart["hdd_used"], &ValueInt))
			pClient->m_Stats.m_HDDUsed = ValueInt;
		if(json_get_double(rStart["cpu"], &ValueDouble))
			pClient->m_Stats.m_CPU = ValueDouble;
		if(json_get_bool(rStart["online4"], &ValueBool) && pClient->m_ClientNetType == NETTYPE_IPV6)
			pClient->m_Stats.m_Online4 = ValueBool;
		if(json_get_bool(rStart["online6"], &ValueBool) && pClient->m_ClientNetType == NETTYPE_IPV4)
			pClient->m_Stats.m_Online6 = ValueBool;
		json_copy_string(pClient->m_Stats.m_aCustom, sizeof(pClient->m_Stats.m_aCustom), rStart["custom"]);
		// One-way delay: clients stamp "sent" (epoch ms) just before sending.
		// Reject implausible values (clock skew / stale timestamp) as unknown.
		int64_t SentMs;
		if(json_get_int64(rStart["sent"], &SentMs) && SentMs > 0)
		{
			int64_t DelayMs = time_get() / 1000 - SentMs;
			if(DelayMs >= 0 && DelayMs <= 60000)
				pClient->m_Stats.m_Delay = DelayMs;
		}

		if(m_Config.m_Verbose)
		{
			dbg_msg("main", "Uptime: %" PRId64 "\nLoad: %f\nNetworkRx: %" PRId64 "\nNetworkTx: %" PRId64 "\nMemTotal: %" PRId64 "\nMemUsed: %" PRId64 "\nSwapTotal: %" PRId64 "\nSwapUsed: %" PRId64 "\nHDDTotal: %" PRId64 "\nHDDUsed: %" PRId64 "\nCPU: %f\n",
				pClient->m_Stats.m_Uptime, pClient->m_Stats.m_Load, pClient->m_Stats.m_NetworkRx, pClient->m_Stats.m_NetworkTx, pClient->m_Stats.m_MemTotal, pClient->m_Stats.m_MemUsed, pClient->m_Stats.m_SwapTotal, pClient->m_Stats.m_SwapUsed, pClient->m_Stats.m_HDDTotal, pClient->m_Stats.m_HDDUsed, pClient->m_Stats.m_CPU);
		}

		// clean up
		json_value_free(pJsonData);

		HistoryRecord(pClient, pClient->m_Stats.m_CPU, pClient->m_Stats.m_NetworkRx, pClient->m_Stats.m_NetworkTx, pClient->m_Stats.m_Delay);

		if(pClient->m_Stats.m_Pong)
			m_Server.Network()->Send(ClientNetID, "0");
		return 0;
	}
	else if(str_comp_num(pMessage, "pong", sizeof("pong")-1) == 0
		&& (pMessage[sizeof("pong")-1] == 0 || pMessage[sizeof("pong")-1] == ' ' || pMessage[sizeof("pong")-1] == '\t'))
	{
		char *pData = str_skip_whitespaces(&pMessage[sizeof("pong")-1]);

		if(!str_comp(pData, "0") || !str_comp(pData, "off"))
			pClient->m_Stats.m_Pong = false;
		else if(!str_comp(pData, "1") || !str_comp(pData, "on"))
			pClient->m_Stats.m_Pong = true;

		return 0;
	}

	if(pClient->m_Stats.m_Pong)
		m_Server.Network()->Send(ClientNetID, "1");

	return 1;
}

void CMain::JSONUpdateThread(void *pUser)
{
	CJSONUpdateThreadData *m_pJSONUpdateThreadData = (CJSONUpdateThreadData *)pUser;
	CClient *pClients = m_pJSONUpdateThreadData->pClients;
	CConfig *pConfig = m_pJSONUpdateThreadData->pConfig;

	try
	{
	while(gs_Running)
	{
		// Each client may carry up to HISTORY_MAX_SAMPLES history entries (~84 bytes each).
		const int FileCapacity = NET_MAX_CLIENTS * (8192 + CClient::HISTORY_MAX_SAMPLES * 84) + 1024;
		// Per-server sample files: at most HISTORY_STATS_MAX_SAMPLES entries (~84 bytes each).
		const int SampleCapacity = NET_MAX_CLIENTS * (1024 + CClient::HISTORY_STATS_MAX_SAMPLES * 84 + 256) + 1024;
		const int MsgCapacity = NET_MAX_CLIENTS * 256 + 256;
		char *aFileBuf = (char *)mem_alloc(FileCapacity, 1);
		char *aHistoryBuf = (char *)mem_alloc(FileCapacity, 1);
		char *aSamplesBuf = (char *)mem_alloc(SampleCapacity, 1);
		char *aMsgBuff = (char *)mem_alloc(MsgCapacity, 1);
		struct CSampleFile
		{
			char aPath[1024];
			int m_Offset;
			int m_Length;
		} aSampleFiles[NET_MAX_CLIENTS];
		int SampleFileCount = 0;
		if(!aFileBuf || !aHistoryBuf || !aSamplesBuf || !aMsgBuff)
		{
			mem_free(aFileBuf);
			mem_free(aHistoryBuf);
			mem_free(aSamplesBuf);
			mem_free(aMsgBuff);
			thread_sleep(1000);
			continue;
		}
		char *pBuf = aFileBuf;
		char *pMsgBuf = aMsgBuff;
		char *pSampleBuf = aSamplesBuf;
		int FileLength = 0;
		int HistoryLength = 0;
		bool HistoryDirty = false;

		{
			std::lock_guard<std::recursive_mutex> Lock(*m_pJSONUpdateThreadData->pClientsMutex);

			str_format(pBuf, FileCapacity, "{\n\"servers\": [\n");
			pBuf += strlen(pBuf);

			bool HasEntry = false;
			for(int i = 0; i < NET_MAX_CLIENTS; i++)
			{
				if(!pClients[i].m_Active || pClients[i].m_Disabled)
					continue;
				HistoryPrune(&pClients[i], (int64_t)time(0));
				CMain::CClient::CHistorySample aStatsSamples[CClient::HISTORY_STATS_MAX_SAMPLES];
				int SampleCount = HistoryBuildStatsSamples(&pClients[i], (int64_t)time(0),
					aStatsSamples, CClient::HISTORY_STATS_MAX_SAMPLES);
				char aSamplePath[1024];
				char aSamplesUrl[1024];
				HistorySamplePaths(pConfig, pClients[i].m_aUsername,
					aSamplePath, sizeof(aSamplePath), aSamplesUrl, sizeof(aSamplesUrl));
				// Build this server's sample file (written after the lock is
				// released). stats.json only carries the "samples" URL to it.
				if(aSamplePath[0] && SampleFileCount < NET_MAX_CLIENTS
					&& SampleCapacity - (pSampleBuf - aSamplesBuf) >= 1024 + SampleCount * 84 + 256)
				{
					char aEscapedUsername[256];
					json_escape(aEscapedUsername, sizeof(aEscapedUsername), pClients[i].m_aUsername);
					int SampleOffset = (int)(pSampleBuf - aSamplesBuf);
					str_format(pSampleBuf, SampleCapacity - (pSampleBuf - aSamplesBuf),
						"{ \"username\": \"%s\", \"history\": [", aEscapedUsername);
					pSampleBuf += strlen(pSampleBuf);
					for(int s = 0; s < SampleCount; s++)
					{
						const CMain::CClient::CHistorySample &Sample = aStatsSamples[s];
						str_format(pSampleBuf, SampleCapacity - (pSampleBuf - aSamplesBuf),
							"%s{\"t\":%lld,\"cpu\":%.1f,\"network_rx\":%lld,\"network_tx\":%lld,\"delay\":%lld}",
							s ? ", " : "", (long long)Sample.m_Time, Sample.m_Cpu, (long long)Sample.m_NetworkRx, (long long)Sample.m_NetworkTx, (long long)Sample.m_Delay);
						pSampleBuf += strlen(pSampleBuf);
					}
					str_format(pSampleBuf, SampleCapacity - (pSampleBuf - aSamplesBuf),
						"], \"updated\": \"%lld\" }", (long long)time(0));
					pSampleBuf += strlen(pSampleBuf);
					str_copy(aSampleFiles[SampleFileCount].aPath, aSamplePath, sizeof(aSampleFiles[SampleFileCount].aPath));
					aSampleFiles[SampleFileCount].m_Offset = SampleOffset;
					aSampleFiles[SampleFileCount].m_Length = (int)(pSampleBuf - aSamplesBuf) - SampleOffset;
					++SampleFileCount;
				}
				// reserve room for one full entry plus the trailer so
				// str_format never truncates into malformed JSON
				if(FileCapacity - (pBuf - aFileBuf) < 8192 + 256)
					break;

				char aEscapedName[1024];
				char aEscapedType[1024];
				char aEscapedHost[1024];
				char aEscapedLocation[1024];
				json_escape(aEscapedName, sizeof(aEscapedName), pClients[i].m_aName);
				json_escape(aEscapedType, sizeof(aEscapedType), pClients[i].m_aType);
				json_escape(aEscapedHost, sizeof(aEscapedHost), pClients[i].m_aHost);
				json_escape(aEscapedLocation, sizeof(aEscapedLocation), pClients[i].m_aLocation);

				pClients[i].m_clientObserver.setConnected(pClients[i].m_Connected);
				if(pClients[i].m_Connected)
				{
					char aUptime[16];
					int Days = pClients[i].m_Stats.m_Uptime/60.0/60.0/24.0;
					if(Days > 0)
					{
						if(Days > 1)
							str_format(aUptime, sizeof(aUptime), "%d days", Days);
						else
							str_format(aUptime, sizeof(aUptime), "%d day", Days);
					}
					else
						str_format(aUptime, sizeof(aUptime), "%02d:%02d:%02d", (int)(pClients[i].m_Stats.m_Uptime/60.0/60.0), (int)((pClients[i].m_Stats.m_Uptime/60)%60), (int)((pClients[i].m_Stats.m_Uptime)%60));

					char aEscapedCustom[4096];
					json_escape(aEscapedCustom, sizeof(aEscapedCustom), pClients[i].m_Stats.m_aCustom);

					str_format(pBuf, FileCapacity - (pBuf - aFileBuf), "{ \"name\": \"%s\", \"type\": \"%s\", \"host\": \"%s\", \"location\": \"%s\", \"online4\": %s, \"online6\": %s, \"uptime\": \"%s\", \"load\": %.2f, \"network_rx\": %" PRId64 ", \"network_tx\": %" PRId64 ", \"network_in\": %" PRId64 ", \"network_out\": %" PRId64 ", \"traffic_rst_day\": %" PRId64 ", \"cpu\": %d, \"delay\": %" PRId64 ", \"memory_total\": %" PRId64 ", \"memory_used\": %" PRId64 ", \"swap_total\": %" PRId64 ", \"swap_used\": %" PRId64 ", \"hdd_total\": %" PRId64 ", \"hdd_used\": %" PRId64 ", \"custom\": \"%s\", \"samples\": \"%s\" }",
						aEscapedName, aEscapedType, aEscapedHost, aEscapedLocation, pClients[i].m_Stats.m_Online4 ? "true" : "false", pClients[i].m_Stats.m_Online6 ? "true" : "false",	aUptime, pClients[i].m_Stats.m_Load, pClients[i].m_Stats.m_NetworkRx, pClients[i].m_Stats.m_NetworkTx, pClients[i].m_Stats.m_NetworkIn, pClients[i].m_Stats.m_NetworkOut, pClients[i].m_Stats.m_TrafficRstDay, (int)pClients[i].m_Stats.m_CPU, pClients[i].m_Stats.m_Delay, pClients[i].m_Stats.m_MemTotal, pClients[i].m_Stats.m_MemUsed, pClients[i].m_Stats.m_SwapTotal, pClients[i].m_Stats.m_SwapUsed, pClients[i].m_Stats.m_HDDTotal, pClients[i].m_Stats.m_HDDUsed, aEscapedCustom, aSamplesUrl);
					pBuf += strlen(pBuf);

					pClients[i].m_clientObserver.setIpv4Online(pClients[i].m_Stats.m_Online4);
					pClients[i].m_clientObserver.setIpv6Online(pClients[i].m_Stats.m_Online6);
					pClients[i].m_clientObserver.setCPU(pClients[i].m_Stats.m_CPU);
				}
				else
				{
					str_format(pBuf, FileCapacity - (pBuf - aFileBuf), "{ \"name\": \"%s\", \"type\": \"%s\", \"host\": \"%s\", \"location\": \"%s\", \"online4\": false, \"online6\": false, \"samples\": \"%s\" }",
						aEscapedName, aEscapedType, aEscapedHost, aEscapedLocation, aSamplesUrl);
					pBuf += strlen(pBuf);
				}
				// The entry ends here: samples are written to the server's
				// own history-<username>.json file, fetched on demand.
				str_format(pBuf, FileCapacity - (pBuf - aFileBuf), ",\n");
				pBuf += strlen(pBuf);
				HasEntry = true;

				pClients[i].m_clientObserver.shouldSendMsg();
				if (strlen(pClients[i].m_clientObserver.m_aMsg) > 0)
				{
					if(MsgCapacity - (pMsgBuf - aMsgBuff) > 1)
					{
						str_format(pMsgBuf, MsgCapacity - (pMsgBuf - aMsgBuff), "%s\n", pClients[i].m_clientObserver.m_aMsg);
						pMsgBuf += strlen(pMsgBuf);
					}
					pClients[i].m_clientObserver.resetMsg();
				}
			}
			char *pEnd = HasEntry ? pBuf - 2 : pBuf;
			if(!m_pJSONUpdateThreadData->m_ReloadRequired)
				str_format(pEnd, FileCapacity - (pEnd - aFileBuf), "\n],\n\"updated\": \"%lld\"\n}", (long long)time(0));
			else
			{
				str_format(pEnd, FileCapacity - (pEnd - aFileBuf), "\n],\n\"updated\": \"%lld\",\n\"reload\": true\n}", (long long)time(0));
				m_pJSONUpdateThreadData->m_ReloadRequired--;
			}
			FileLength = (int)((pEnd + strlen(pEnd)) - aFileBuf);

			// Persist finalized history so it survives a restart. Only written
			// when a minute bucket closed since the last save.
			for(int i = 0; i < NET_MAX_CLIENTS; i++)
			{
				if(pClients[i].m_Active && !pClients[i].m_Disabled && pClients[i].m_History.m_Dirty)
				{
					HistoryDirty = true;
					break;
				}
			}
			if(HistoryDirty)
			{
				char *pHistBuf = aHistoryBuf;
				str_format(pHistBuf, FileCapacity, "{\n\"servers\": [\n");
				pHistBuf += strlen(pHistBuf);
				bool HasHistEntry = false;
				for(int i = 0; i < NET_MAX_CLIENTS; i++)
				{
					if(!pClients[i].m_Active || pClients[i].m_Disabled || pClients[i].m_History.m_Count == 0)
						continue;
					if(FileCapacity - (pHistBuf - aHistoryBuf) < 1024 + pClients[i].m_History.m_Count * 84 + 256)
						break;
					char aEscapedUsername[256];
					json_escape(aEscapedUsername, sizeof(aEscapedUsername), pClients[i].m_aUsername);
					str_format(pHistBuf, FileCapacity - (pHistBuf - aHistoryBuf), "{ \"username\": \"%s\", \"history\": [", aEscapedUsername);
					pHistBuf += strlen(pHistBuf);
					for(int s = 0; s < pClients[i].m_History.m_Count; s++)
					{
						CMain::CClient::CHistorySample Sample;
						if(!HistorySampleAt(&pClients[i], s, &Sample) || Sample.m_Time != pClients[i].m_History.m_aSamples[(pClients[i].m_History.m_Head + s) % CClient::HISTORY_MAX_SAMPLES].m_Time)
							break;
						// Only finalized samples are persisted, not the open bucket.
						str_format(pHistBuf, FileCapacity - (pHistBuf - aHistoryBuf), "%s{\"t\":%lld,\"cpu\":%.1f,\"network_rx\":%lld,\"network_tx\":%lld,\"delay\":%lld}",
							s ? ", " : "", (long long)Sample.m_Time, Sample.m_Cpu, (long long)Sample.m_NetworkRx, (long long)Sample.m_NetworkTx, (long long)Sample.m_Delay);
						pHistBuf += strlen(pHistBuf);
					}
					str_format(pHistBuf, FileCapacity - (pHistBuf - aHistoryBuf), " ] },\n");
					pHistBuf += strlen(pHistBuf);
					pClients[i].m_History.m_Dirty = false;
					HasHistEntry = true;
				}
				char *pHistEnd = HasHistEntry ? pHistBuf - 2 : pHistBuf;
				str_format(pHistEnd, FileCapacity - (pHistEnd - aHistoryBuf), "\n],\n\"updated\": \"%lld\"\n}", (long long)time(0));
				HistoryLength = (int)((pHistEnd + strlen(pHistEnd)) - aHistoryBuf);
			}
		}

		char aJSONFileTmp[1024];
		str_format(aJSONFileTmp, sizeof(aJSONFileTmp), "%s~", pConfig->m_aJSONFile);
		IOHANDLE File = io_open(aJSONFileTmp, IOFLAG_WRITE);
		if(!File)
		{
			dbg_msg("main", "Couldn't open %s", aJSONFileTmp);
			mem_free(aFileBuf);
			mem_free(aHistoryBuf);
			mem_free(aSamplesBuf);
			mem_free(aMsgBuff);
			thread_sleep(1000);
			continue;
		}
		io_write(File, aFileBuf, FileLength);
		io_flush(File);
		io_close(File);
		fs_rename(aJSONFileTmp, pConfig->m_aJSONFile);

		if(HistoryDirty && HistoryLength > 0 && pConfig->m_aHistoryFile[0])
		{
			char aHistoryFileTmp[1024];
			str_format(aHistoryFileTmp, sizeof(aHistoryFileTmp), "%s~", pConfig->m_aHistoryFile);
			IOHANDLE HistoryFile = io_open(aHistoryFileTmp, IOFLAG_WRITE);
			if(HistoryFile)
			{
				io_write(HistoryFile, aHistoryBuf, HistoryLength);
				io_flush(HistoryFile);
				io_close(HistoryFile);
				fs_rename(aHistoryFileTmp, pConfig->m_aHistoryFile);
			}
			else
				dbg_msg("main", "Couldn't open %s", aHistoryFileTmp);
		}

		// Per-server sample files, built under the lock above.
		for(int f = 0; f < SampleFileCount; f++)
		{
			char aSampleFileTmp[1024];
			str_format(aSampleFileTmp, sizeof(aSampleFileTmp), "%s~", aSampleFiles[f].aPath);
			IOHANDLE SampleFile = io_open(aSampleFileTmp, IOFLAG_WRITE);
			if(SampleFile)
			{
				io_write(SampleFile, aSamplesBuf + aSampleFiles[f].m_Offset, aSampleFiles[f].m_Length);
				io_flush(SampleFile);
				io_close(SampleFile);
				fs_rename(aSampleFileTmp, aSampleFiles[f].aPath);
			}
			else
				dbg_msg("main", "Couldn't open %s", aSampleFileTmp);
		}

		if (pMsgBuf - aMsgBuff > 0) {
			m_pJSONUpdateThreadData->pMsgBot->sendMessage(aMsgBuff);
		}
		mem_free(aFileBuf);
		mem_free(aHistoryBuf);
		mem_free(aSamplesBuf);
		mem_free(aMsgBuff);
		thread_sleep(1000);
	}
	}
	catch(const std::exception &e)
	{
		dbg_msg("main", "JSONUpdateThread terminated by exception: %s", e.what());
		gs_Running = 0;
		gs_ExitSignal = -1;
	}
	catch(...)
	{
		dbg_msg("main", "JSONUpdateThread terminated by unknown exception.");
		gs_Running = 0;
		gs_ExitSignal = -1;
	}
	dbg_msg("main", "JSONUpdateThread exiting.");
}

void CMain::LoadHistory()
{
	if(!m_Config.m_aHistoryFile[0])
		return;
	IOHANDLE File = io_open(m_Config.m_aHistoryFile, IOFLAG_READ);
	if(!File)
		return; // no history yet: first run
	int FileSize = (int)io_length(File);
	if(FileSize <= 0)
	{
		io_close(File);
		return;
	}
	char *pFileData = (char *)mem_alloc(FileSize + 1, 1);
	if(!pFileData)
	{
		io_close(File);
		return;
	}
	if(io_read(File, pFileData, FileSize) != (unsigned)FileSize)
	{
		dbg_msg("main", "Couldn't read %s", m_Config.m_aHistoryFile);
		io_close(File);
		mem_free(pFileData);
		return;
	}
	pFileData[FileSize] = 0;
	io_close(File);

	json_settings JsonSettings;
	mem_zero(&JsonSettings, sizeof(JsonSettings));
	char aError[256];
	json_value *pJsonData = json_parse_ex(&JsonSettings, pFileData, strlen(pFileData), aError);
	if(!pJsonData)
	{
		dbg_msg("main", "JSON Error in file %s: %s (starting with empty history)", m_Config.m_aHistoryFile, aError);
		mem_free(pFileData);
		return;
	}

	std::lock_guard<std::recursive_mutex> Lock(m_ClientsMutex);
	int64_t Now = (int64_t)time(0);
	const json_value &rServers = (*pJsonData)["servers"];
	if(rServers.type == json_array)
	{
		for(unsigned i = 0; i < rServers.u.array.length; i++)
		{
			char aUsername[128];
			json_copy_string(aUsername, sizeof(aUsername), rServers[i]["username"]);
			CClient *pClient = 0;
			for(int j = 0; j < NET_MAX_CLIENTS; j++)
			{
				if(Client(j)->m_Active && !Client(j)->m_Disabled && str_comp(Client(j)->m_aUsername, aUsername) == 0)
				{
					pClient = Client(j);
					break;
				}
			}
			if(!pClient)
				continue;
			const json_value &rHistory = rServers[i]["history"];
			if(rHistory.type != json_array)
				continue;
			for(unsigned s = 0; s < rHistory.u.array.length; s++)
			{
				int64_t T, Rx, Tx;
				double Cpu;
				if(!json_get_int64(rHistory[s]["t"], &T) || !json_get_double(rHistory[s]["cpu"], &Cpu)
					|| !json_get_int64(rHistory[s]["network_rx"], &Rx) || !json_get_int64(rHistory[s]["network_tx"], &Tx))
					continue;
				if(T <= 0 || T < Now - CClient::HISTORY_WINDOW_SEC || Cpu < 0 || Rx < 0 || Tx < 0)
					continue;
				CMain::CClient::CHistorySample Sample;
				Sample.m_Time = T - T % CClient::HISTORY_BUCKET_SEC;
				Sample.m_Cpu = Cpu;
				Sample.m_NetworkRx = Rx;
				Sample.m_NetworkTx = Tx;
				// "delay" is absent in history files written before it was recorded.
				int64_t Delay;
				Sample.m_Delay = json_get_int64(rHistory[s]["delay"], &Delay) && Delay >= -1 && Delay <= 60000 ? Delay : -1;
				HistoryPush(pClient, Sample);
			}
			pClient->m_History.m_Dirty = false;
		}
	}
	json_value_free(pJsonData);
	mem_free(pFileData);
}

int CMain::ReadConfig()
{
	// Refresh file-supplied variables (e.g. rotated passwords) before
	// reading config.json; real environment variables are never clobbered.
	if(m_Config.m_aEnvFile[0] && LoadEnvFile(m_Config.m_aEnvFile, true) != 0)
		dbg_msg("main", "Warning: could not reload env file %s, keeping previous values.", m_Config.m_aEnvFile);
	// read and parse config
	IOHANDLE File = io_open(m_Config.m_aConfigFile, IOFLAG_READ);
	if(!File)
	{
		dbg_msg("main", "Couldn't open %s", m_Config.m_aConfigFile);
		return 1;
	}
	int FileSize = (int)io_length(File);
	char *pFileData = (char *)mem_alloc(FileSize + 1, 1);
	if(!pFileData)
	{
		io_close(File);
		return 1;
	}
	if(io_read(File, pFileData, FileSize) != (unsigned)FileSize)
	{
		dbg_msg("main", "Couldn't read %s", m_Config.m_aConfigFile);
		io_close(File);
		mem_free(pFileData);
		return 1;
	}
	pFileData[FileSize] = 0;
	io_close(File);

	// parse json data
	json_settings JsonSettings;
	mem_zero(&JsonSettings, sizeof(JsonSettings));
	char aError[256];
	json_value *pJsonData = json_parse_ex(&JsonSettings, pFileData, strlen(pFileData), aError);
	if(!pJsonData)
	{
		dbg_msg("main", "JSON Error in file %s: %s", m_Config.m_aConfigFile, aError);
		mem_free(pFileData);
		return 1;
	}

	std::lock_guard<std::recursive_mutex> Lock(m_ClientsMutex);

	// reset clients
	for(int i = 0; i < NET_MAX_CLIENTS; i++)
	{
		if(!Client(i)->m_Active || !Client(i)->m_Connected)
			continue;

		m_Server.Network()->Drop(Client(i)->m_ClientNetID, "Server reloading...");
	}
	// History is keyed by username, not by slot, so a reload must not wipe it.
	struct CHistorySnapshot
	{
		char m_aUsername[128];
		CClient::CHistory m_History;
	};
	CHistorySnapshot *pSnapshots = (CHistorySnapshot *)mem_alloc(sizeof(CHistorySnapshot) * NET_MAX_CLIENTS, 1);
	int SnapshotCount = 0;
	if(pSnapshots)
	{
		for(int i = 0; i < NET_MAX_CLIENTS; i++)
		{
			if(!Client(i)->m_Active || !Client(i)->m_aUsername[0])
				continue;
			str_copy(pSnapshots[SnapshotCount].m_aUsername, Client(i)->m_aUsername, sizeof(pSnapshots[SnapshotCount].m_aUsername));
			pSnapshots[SnapshotCount].m_History = Client(i)->m_History;
			++SnapshotCount;
		}
	}
	mem_zero(m_aClients, sizeof(m_aClients));
	for(int i = 0; i < NET_MAX_CLIENTS; i++)
		m_aClients[i].m_ClientNetID = -1;

	// extract data
	int ID = 0;
	const json_value &rStart = (*pJsonData)["servers"];
	if(rStart.type == json_array)
	{
		for(unsigned i = 0; i < rStart.u.array.length; i++)
		{
			if(ID >= NET_MAX_CLIENTS)
			{
				dbg_msg("main", "Ignoring server #%u: maximum of %d clients reached.", i, NET_MAX_CLIENTS);
				continue;
			}
			char aUsername[128];
			json_copy_string(aUsername, sizeof(aUsername), rStart[i]["username"]);
			for(int j = 0; j < ID; ++j)
			{
				if(str_comp(Client(j)->m_aUsername, aUsername) == 0)
				{
					dbg_msg("main", "Ignoring duplicate username \"%s\" (first entry wins).", aUsername);
					goto NextEntry;
				}
			}

			char aPassword[128];
			char aPasswordEnv[128];
			json_copy_string(aPasswordEnv, sizeof(aPasswordEnv), rStart[i]["password_env"]);
			if(aPasswordEnv[0])
			{
				const char *pEnvValue = getenv(aPasswordEnv);
				if(!pEnvValue || !*pEnvValue)
				{
					dbg_msg("main", "Ignoring server #%u: environment variable %s for user \"%s\" is not set.", i, aPasswordEnv, aUsername);
					goto NextEntry;
				}
				str_copy(aPassword, pEnvValue, sizeof(aPassword));
			}
			else
				json_copy_string(aPassword, sizeof(aPassword), rStart[i]["password"]);

			Client(ID)->m_Active = true;
			Client(ID)->m_Disabled = rStart[i]["disabled"].type == json_boolean && rStart[i]["disabled"].u.boolean != 0;
			json_copy_string(Client(ID)->m_aName, sizeof(Client(ID)->m_aName), rStart[i]["name"]);
			json_copy_string(Client(ID)->m_aUsername, sizeof(Client(ID)->m_aUsername), rStart[i]["username"]);
			json_copy_string(Client(ID)->m_aType, sizeof(Client(ID)->m_aType), rStart[i]["type"]);
			json_copy_string(Client(ID)->m_aHost, sizeof(Client(ID)->m_aHost), rStart[i]["host"]);
			json_copy_string(Client(ID)->m_aLocation, sizeof(Client(ID)->m_aLocation), rStart[i]["location"]);
			str_copy(Client(ID)->m_aPassword, aPassword, sizeof(Client(ID)->m_aPassword));

			if(m_Config.m_Verbose)
			{
				if(Client(ID)->m_Disabled)
					dbg_msg("main", "[#%d: Name: \"%s\", Username: \"%s\", Type: \"%s\", Host: \"%s\", Location: \"%s\", Password: ***]",
						ID, Client(ID)->m_aName, Client(ID)->m_aUsername, Client(ID)->m_aType, Client(ID)->m_aHost, Client(ID)->m_aLocation);
				else
					dbg_msg("main", "#%d: Name: \"%s\", Username: \"%s\", Type: \"%s\", Host: \"%s\", Location: \"%s\", Password: ***",
						ID, Client(ID)->m_aName, Client(ID)->m_aUsername, Client(ID)->m_aType, Client(ID)->m_aHost, Client(ID)->m_aLocation);

			}
            
            Client(ID)->m_clientObserver.setUsername(Client(ID)->m_aUsername);
			Client(ID)->m_clientObserver.setDisableIPv6Msg(rStart[i]["IPv6MsgDisabled"].type == json_boolean && rStart[i]["IPv6MsgDisabled"].u.boolean != 0);
			Client(ID)->m_clientObserver.setDisableAllMsg(rStart[i]["AllMsgDisabled"].type == json_boolean && rStart[i]["AllMsgDisabled"].u.boolean != 0);
            Client(ID)->m_clientObserver.resetMsg();
			ID++;
		NextEntry:;
		}
	}

	// clean up
	json_value_free(pJsonData);
	mem_free(pFileData);

	if(pSnapshots)
	{
		for(int i = 0; i < NET_MAX_CLIENTS; i++)
		{
			if(!Client(i)->m_Active || !Client(i)->m_aUsername[0])
				continue;
			for(int s = 0; s < SnapshotCount; s++)
			{
				if(str_comp(pSnapshots[s].m_aUsername, Client(i)->m_aUsername) == 0)
				{
					Client(i)->m_History = pSnapshots[s].m_History;
					break;
				}
			}
		}
		mem_free(pSnapshots);
	}

	// tell clients to reload the page
	m_JSONUpdateThreadData.m_ReloadRequired = 2;

	return 0;
}

void CMain::StartBotThread(void *pBot)
{
    MessageBot *pBotLocal = (MessageBot*)pBot;
	try
	{
		//start msg bot
		pBotLocal->startBot();
	}
	catch(const std::exception &e)
	{
		dbg_msg("Bot", "startBot terminated by exception: %s", e.what());
		gs_Running = 0;
		gs_ExitSignal = -1;
	}
	catch(...)
	{
		dbg_msg("Bot", "startBot terminated by unknown exception.");
		gs_Running = 0;
		gs_ExitSignal = -1;
	}
}

int CMain::Run()
{
	if(m_Server.Init(this, m_Config.m_aBindAddr, m_Config.m_Port))
		return 1;

	if(ReadConfig())
		return 1;

	LoadHistory();
	dbg_msg("main", "Listening on %s:%d (verbose=%d, config=%s, web-dir=%s)",
		m_Config.m_aBindAddr[0] ? m_Config.m_aBindAddr : "*", m_Config.m_Port,
		m_Config.m_Verbose ? 1 : 0, m_Config.m_aConfigFile, m_Config.m_aWebDir);

    void *BotThread = thread_create_ex(StartBotThread, &m_msgBot);
	if(!BotThread)
	{
		dbg_msg("main", "Failed to create bot thread; exiting.");
		return 1;
	}

	// Start JSON Update Thread
	m_JSONUpdateThreadData.m_ReloadRequired = 2;
	m_JSONUpdateThreadData.pClients = m_aClients;
	m_JSONUpdateThreadData.pConfig = &m_Config;
	m_JSONUpdateThreadData.pMsgBot = &m_msgBot;
	m_JSONUpdateThreadData.pClientsMutex = &m_ClientsMutex;
	void *LoadThread = thread_create_ex(JSONUpdateThread, &m_JSONUpdateThreadData);
	if(!LoadThread)
	{
		dbg_msg("main", "Failed to create JSON update thread; exiting.");
		m_msgBot.Stop();
		thread_wait(BotThread);
		return 1;
	}
	//thread_detach(LoadThread);
    
	while(gs_Running)
	{
		if(gs_ReloadConfig)
		{
			int ReloadSignal = gs_ReloadSignal;
			gs_ReloadConfig = 0;
			gs_ReloadSignal = 0;
			dbg_msg("main", "[RELOAD] Caught signal %d, reloading configuration.", ReloadSignal);
			if(ReadConfig())
				dbg_msg("main", "Reload failed, keeping previous configuration.");
			else
				m_Server.NetBan()->UnbanAll();
		}

		m_Server.Update();

		// wait for incomming data
		net_socket_read_wait(*m_Server.Network()->Socket(), 10);
	}

	if(gs_ExitSignal > 0)
		dbg_msg("main", "[EXIT] Caught signal %d, shutting down.", gs_ExitSignal);
	else if(gs_ExitSignal < 0)
		dbg_msg("main", "[EXIT] Worker thread failed, shutting down.");
	dbg_msg("server", "Closing.");
	m_Server.Network()->Close();
	m_msgBot.Stop();
    thread_wait(BotThread);
	thread_wait(LoadThread);
	dbg_msg("server", "Shutdown complete.");

	return 0;
}

int main(int argc, const char *argv[])
{
	int RetVal;
	dbg_logger_stdout();
#if defined(CONF_FAMILY_UNIX)
	InstallSignalHandlers();
#endif
	std::set_terminate(TerminateFunc);
#if defined(CONF_FAMILY_UNIX)
	dbg_msg("main", "sergate starting (pid=%d)", (int)getpid());
#else
	dbg_msg("main", "sergate starting");
#endif

	char aUsage[128];
	CConfig Config;
	str_format(aUsage, sizeof(aUsage), "%s [options]", argv[0]);
	const char *pConfigFile = 0;
	const char *pWebDir = 0;
	const char *pBindAddr = 0;
	const char *pEnvFile = 0;
	int iVerbose = 0; // argparse OPT_BOOLEAN counts, it does not store a bool
	int pPort = -1;

	struct argparse_option aOptions[] = {
		OPT_HELP(),
		OPT_BOOLEAN('v', "verbose", &iVerbose, "Verbose output", 0),
		OPT_STRING('c', "config", &pConfigFile, "Config file to use", 0),
		OPT_STRING('d', "web-dir", &pWebDir, "Location of the web directory", 0),
		OPT_STRING('b', "bind", &pBindAddr, "Bind to address", 0),
		OPT_INTEGER('p', "port", &pPort, "Listen on port", 0),
		OPT_STRING('e', "env", &pEnvFile, "Env file to load (default: server.env next to the config file)", 0),
		OPT_END(),
	};
	struct argparse Argparse;
	argparse_init(&Argparse, aOptions, aUsage, 0);
	argc = argparse_parse(&Argparse, argc, argv);

	// Resolve the config path first: the auto-discovered env file lives
	// next to it. A real-environment SERGATE_CONFIG counts as a hint for
	// discovery only; the env file below may still set it for real.
	if(pConfigFile)
		str_copy(Config.m_aConfigFile, pConfigFile, sizeof(Config.m_aConfigFile));
	else if(const char *pEnvConfig = getenv("SERGATE_CONFIG"); pEnvConfig && *pEnvConfig)
		str_copy(Config.m_aConfigFile, pEnvConfig, sizeof(Config.m_aConfigFile));

	bool bExplicitEnv = pEnvFile != 0;
	if(!pEnvFile)
		pEnvFile = getenv("SERVERSTATUS_ENV");
	if(!pEnvFile || !*pEnvFile)
	{
		pEnvFile = ResolveAutoEnvFile(Config.m_aConfigFile);
		bExplicitEnv = false;
	}
	if(pEnvFile && *pEnvFile)
	{
		if(LoadEnvFile(pEnvFile, false) != 0)
		{
			if(bExplicitEnv)
			{
				dbg_msg("main", "ERROR: Can't open env file: %s", pEnvFile);
				dbg_msg("main", "sergate exiting with code 1");
				return 1;
			}
		}
		else
			str_copy(Config.m_aEnvFile, pEnvFile, sizeof(Config.m_aEnvFile));
	}

	if(!pConfigFile && getenv("SERGATE_CONFIG") && *getenv("SERGATE_CONFIG"))
		str_copy(Config.m_aConfigFile, getenv("SERGATE_CONFIG"), sizeof(Config.m_aConfigFile));

	// Command-line flags win over the environment (process + env file).
	if(iVerbose)
		Config.m_Verbose = true;
	else if(env_truthy(getenv("SERGATE_VERBOSE")))
		Config.m_Verbose = true;
	if(pPort > 0)
		Config.m_Port = pPort;
	else if(const char *pEnvPort = getenv("SERGATE_PORT"); pEnvPort && *pEnvPort && str_toint(pEnvPort) > 0)
		Config.m_Port = str_toint(pEnvPort);
	if(pWebDir)
		str_copy(Config.m_aWebDir, pWebDir, sizeof(Config.m_aWebDir));
	else if(const char *pEnvWebDir = getenv("SERGATE_WEB_DIR"); pEnvWebDir && *pEnvWebDir)
		str_copy(Config.m_aWebDir, pEnvWebDir, sizeof(Config.m_aWebDir));
	if(pBindAddr)
		str_copy(Config.m_aBindAddr, pBindAddr, sizeof(Config.m_aBindAddr));
	else if(const char *pEnvBind = getenv("SERGATE_BIND"); pEnvBind && *pEnvBind)
		str_copy(Config.m_aBindAddr, pEnvBind, sizeof(Config.m_aBindAddr));

	if(Config.m_aWebDir[strlen(Config.m_aWebDir)-1] != '/')
		str_append(Config.m_aWebDir, "/", sizeof(Config.m_aWebDir));
	if(!fs_is_dir(Config.m_aWebDir))
	{
		dbg_msg("main", "ERROR: Can't find web directory: %s", Config.m_aWebDir);
		dbg_msg("main", "sergate exiting with code 1");
		return 1;
	}

	char aTmp[1024];
	str_format(aTmp, sizeof(aTmp), "%s%s", Config.m_aWebDir, Config.m_aJSONFile);
	str_copy(Config.m_aJSONFile, aTmp, sizeof(Config.m_aJSONFile));
	str_format(aTmp, sizeof(aTmp), "%s%s", Config.m_aWebDir, Config.m_aHistoryFile);
	str_copy(Config.m_aHistoryFile, aTmp, sizeof(Config.m_aHistoryFile));

	CMain Main(Config);
	RetVal = Main.Run();

	dbg_msg("main", "sergate exiting with code %d", RetVal);
	return RetVal;
}
