#ifndef MAIN_H
#define MAIN_H

#include <stdint.h>
#include <atomic>
#include <mutex>
#include "server.h"
#include "message.h"

class CConfig
{
public:
	bool m_Verbose;
	char m_aConfigFile[1024];
	char m_aEnvFile[1024];
	char m_aWebDir[1024];
	char m_aTemplateFile[1024];
	char m_aJSONFile[1024];
	char m_aHistoryFile[1024];
	char m_aBindAddr[256];
	int m_Port;

	CConfig();
};

class CMain
{
	CConfig m_Config;
	CServer m_Server;
    MessageBot m_msgBot;
	std::recursive_mutex m_ClientsMutex;

public:
	struct CClient
	{
		// One entry per minute, covering the last 24 hours (1440 buckets).
		enum
		{
			HISTORY_MAX_SAMPLES = 1440,
			HISTORY_WINDOW_SEC = 24 * 60 * 60,
			HISTORY_BUCKET_SEC = 60,
			// Sample files only: keep 1-minute resolution for the last hour,
			// average older samples into 5-minute buckets. The internal
			// ring and history.json keep the full 1-minute resolution.
			HISTORY_STATS_RECENT_SEC = 60 * 60,
			HISTORY_STATS_COARSE_BUCKET_SEC = 5 * 60,
			// 60 recent minute samples + the open bucket + one 5-minute
			// sample for each of the remaining 23 hours.
			HISTORY_STATS_MAX_SAMPLES = 60 + (HISTORY_MAX_SAMPLES - 60) / 5 + 1,
		};
		struct CHistorySample
		{
			int64_t m_Time; // minute-aligned unix timestamp
			double m_Cpu; // average CPU percent for the minute
			int64_t m_NetworkRx; // average bytes/sec for the minute
			int64_t m_NetworkTx; // average bytes/sec for the minute
			int64_t m_Delay; // average one-way delay (client -> server) in ms, -1 if unknown
		};
		struct CHistory
		{
			CHistorySample m_aSamples[HISTORY_MAX_SAMPLES];
			int m_Count; // valid samples, oldest at m_Head
			int m_Head;
			// Open (not yet closed) minute bucket, accumulated from updates.
			int64_t m_BucketTime; // 0 when no bucket is open
			double m_CpuSum;
			int64_t m_RxSum;
			int64_t m_TxSum;
			int64_t m_DelaySum;
			int m_DelayCount;
			int m_BucketCount;
			bool m_Dirty; // finalized samples not yet written to history.json
		} m_History;

		bool m_Active;
		bool m_Disabled;
		bool m_Connected;
		int m_ClientNetID;
		int m_ClientNetType;
		char m_aUsername[128];
		char m_aName[128];
		char m_aType[128];
		char m_aHost[128];
		char m_aLocation[128];
		char m_aPassword[128];

		int64 m_TimeConnected;
		int64 m_LastUpdate;

		struct CStats
		{
			bool m_Online4;
			bool m_Online6;
			int64_t m_Uptime;
			double m_Load;
			int64_t m_NetworkRx;
			int64_t m_NetworkTx;
			int64_t m_NetworkIn;
			int64_t m_NetworkOut;
			int64_t m_TrafficRstDay;
			int64_t m_MemTotal;
			int64_t m_MemUsed;
			int64_t m_SwapTotal;
			int64_t m_SwapUsed;
			int64_t m_HDDTotal;
			int64_t m_HDDUsed;
			double m_CPU;
			int64_t m_Delay; // one-way delay of the latest update in ms, -1 if unknown
			char m_aCustom[512];
			// Options
			bool m_Pong;
		} m_Stats;
        
        ClientObserver m_clientObserver;
	} m_aClients[NET_MAX_CLIENTS];

	struct CJSONUpdateThreadData
	{
		CClient *pClients;
		CConfig *pConfig;
		MessageBot *pMsgBot;
		std::recursive_mutex *pClientsMutex;
		std::atomic<short> m_ReloadRequired;
	} m_JSONUpdateThreadData;

	static void JSONUpdateThread(void *pUser);
    static void StartBotThread(void *pBot);
public:
	CMain(CConfig Config);

	void OnNewClient(int ClienNettID, int ClientID);
	void OnDelClient(int ClientNetID);
	int HandleMessage(int ClientNetID, char *pMessage);
	int ReadConfig();
	void LoadHistory();
	int Run();

	CClient *Client(int ClientID) { return &m_aClients[ClientID]; }
	CClient *ClientNet(int ClientNetID);
	const CConfig *Config() const { return &m_Config; }
	int ClientNetToClient(int ClientNetID);
	std::recursive_mutex &ClientsMutex() { return m_ClientsMutex; }
};


#endif
