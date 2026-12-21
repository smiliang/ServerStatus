#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#include <time.h>
#include <atomic>
#include <detect.h>
#include <system.h>
#include <argparse.h>
#include <json.h>
#include "server.h"
#include "main.h"

#if defined(CONF_FAMILY_UNIX)
	#include <signal.h>
#endif

#ifndef PRId64
	#define PRId64 "I64d"
#endif

static std::atomic<int> gs_Running(1);
static std::atomic<int> gs_ReloadConfig(0);

static void ExitFunc(int Signal)
{
	dbg_msg("main", "[EXIT] Caught signal %d\n", Signal);
	gs_Running = 0;
}

static void ReloadFunc(int Signal)
{
	dbg_msg("main", "[RELOAD] Caught signal %d\n", Signal);
	gs_ReloadConfig = 1;
}

CConfig::CConfig()
{
	// Initialize to default values
	m_Verbose = false; // -v, --verbose
	str_copy(m_aConfigFile, "config.json", sizeof(m_aConfigFile)); // -c, --config
	str_copy(m_aWebDir, "../status/", sizeof(m_aWebDir)); // -d, --web-dir
	str_copy(m_aTemplateFile, "template.html", sizeof(m_aTemplateFile));
	str_copy(m_aJSONFile, "json/stats.json", sizeof(m_aJSONFile));
	str_copy(m_aBindAddr, "", sizeof(m_aBindAddr)); // -b, --bind
	m_Port = 35601; // -p, --port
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

		if(m_Config.m_Verbose)
		{
			dbg_msg("main", "Uptime: %" PRId64 "\nLoad: %f\nNetworkRx: %" PRId64 "\nNetworkTx: %" PRId64 "\nMemTotal: %" PRId64 "\nMemUsed: %" PRId64 "\nSwapTotal: %" PRId64 "\nSwapUsed: %" PRId64 "\nHDDTotal: %" PRId64 "\nHDDUsed: %" PRId64 "\nCPU: %f\n",
				pClient->m_Stats.m_Uptime, pClient->m_Stats.m_Load, pClient->m_Stats.m_NetworkRx, pClient->m_Stats.m_NetworkTx, pClient->m_Stats.m_MemTotal, pClient->m_Stats.m_MemUsed, pClient->m_Stats.m_SwapTotal, pClient->m_Stats.m_SwapUsed, pClient->m_Stats.m_HDDTotal, pClient->m_Stats.m_HDDUsed, pClient->m_Stats.m_CPU);
		}

		// clean up
		json_value_free(pJsonData);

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

	while(gs_Running)
	{
		const int FileCapacity = NET_MAX_CLIENTS * 8192 + 1024;
		const int MsgCapacity = NET_MAX_CLIENTS * 256 + 256;
		char *aFileBuf = (char *)mem_alloc(FileCapacity, 1);
		char *aMsgBuff = (char *)mem_alloc(MsgCapacity, 1);
		if(!aFileBuf || !aMsgBuff)
		{
			mem_free(aFileBuf);
			mem_free(aMsgBuff);
			thread_sleep(1000);
			continue;
		}
		char *pBuf = aFileBuf;
		char *pMsgBuf = aMsgBuff;
		int FileLength = 0;

		{
			std::lock_guard<std::recursive_mutex> Lock(*m_pJSONUpdateThreadData->pClientsMutex);

			str_format(pBuf, FileCapacity, "{\n\"servers\": [\n");
			pBuf += strlen(pBuf);

			bool HasEntry = false;
			for(int i = 0; i < NET_MAX_CLIENTS; i++)
			{
				if(!pClients[i].m_Active || pClients[i].m_Disabled)
					continue;
				// reserve room for one full entry plus the trailer so
				// str_format never truncates into malformed JSON
				if(FileCapacity - (pBuf - aFileBuf) < 8192)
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

					str_format(pBuf, FileCapacity - (pBuf - aFileBuf), "{ \"name\": \"%s\", \"type\": \"%s\", \"host\": \"%s\", \"location\": \"%s\", \"online4\": %s, \"online6\": %s, \"uptime\": \"%s\", \"load\": %.2f, \"network_rx\": %" PRId64 ", \"network_tx\": %" PRId64 ", \"network_in\": %" PRId64 ", \"network_out\": %" PRId64 ", \"traffic_rst_day\": %" PRId64 ", \"cpu\": %d, \"memory_total\": %" PRId64 ", \"memory_used\": %" PRId64 ", \"swap_total\": %" PRId64 ", \"swap_used\": %" PRId64 ", \"hdd_total\": %" PRId64 ", \"hdd_used\": %" PRId64 ", \"custom\": \"%s\" },\n",
						aEscapedName, aEscapedType, aEscapedHost, aEscapedLocation, pClients[i].m_Stats.m_Online4 ? "true" : "false", pClients[i].m_Stats.m_Online6 ? "true" : "false",	aUptime, pClients[i].m_Stats.m_Load, pClients[i].m_Stats.m_NetworkRx, pClients[i].m_Stats.m_NetworkTx, pClients[i].m_Stats.m_NetworkIn, pClients[i].m_Stats.m_NetworkOut, pClients[i].m_Stats.m_TrafficRstDay, (int)pClients[i].m_Stats.m_CPU, pClients[i].m_Stats.m_MemTotal, pClients[i].m_Stats.m_MemUsed, pClients[i].m_Stats.m_SwapTotal, pClients[i].m_Stats.m_SwapUsed, pClients[i].m_Stats.m_HDDTotal, pClients[i].m_Stats.m_HDDUsed, aEscapedCustom);
					pBuf += strlen(pBuf);

					pClients[i].m_clientObserver.setIpv4Online(pClients[i].m_Stats.m_Online4);
					pClients[i].m_clientObserver.setIpv6Online(pClients[i].m_Stats.m_Online6);
					pClients[i].m_clientObserver.setCPU(pClients[i].m_Stats.m_CPU);
				}
				else
				{
					str_format(pBuf, FileCapacity - (pBuf - aFileBuf), "{ \"name\": \"%s\", \"type\": \"%s\", \"host\": \"%s\", \"location\": \"%s\", \"online4\": false, \"online6\": false },\n",
						aEscapedName, aEscapedType, aEscapedHost, aEscapedLocation);
					pBuf += strlen(pBuf);
				}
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
		}

		char aJSONFileTmp[1024];
		str_format(aJSONFileTmp, sizeof(aJSONFileTmp), "%s~", pConfig->m_aJSONFile);
		IOHANDLE File = io_open(aJSONFileTmp, IOFLAG_WRITE);
		if(!File)
		{
			dbg_msg("main", "Couldn't open %s", aJSONFileTmp);
			mem_free(aFileBuf);
			mem_free(aMsgBuff);
			thread_sleep(1000);
			continue;
		}
		io_write(File, aFileBuf, FileLength);
		io_flush(File);
		io_close(File);
		fs_rename(aJSONFileTmp, pConfig->m_aJSONFile);

		if (pMsgBuf - aMsgBuff > 0) {
			m_pJSONUpdateThreadData->pMsgBot->sendMessage(aMsgBuff);
		}
		mem_free(aFileBuf);
		mem_free(aMsgBuff);
		thread_sleep(1000);
	}
	dbg_msg("main", "JSONUpdateThread");
}

int CMain::ReadConfig()
{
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
			{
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
			}

			Client(ID)->m_Active = true;
			Client(ID)->m_Disabled = rStart[i]["disabled"].type == json_boolean && rStart[i]["disabled"].u.boolean != 0;
			json_copy_string(Client(ID)->m_aName, sizeof(Client(ID)->m_aName), rStart[i]["name"]);
			json_copy_string(Client(ID)->m_aUsername, sizeof(Client(ID)->m_aUsername), rStart[i]["username"]);
			json_copy_string(Client(ID)->m_aType, sizeof(Client(ID)->m_aType), rStart[i]["type"]);
			json_copy_string(Client(ID)->m_aHost, sizeof(Client(ID)->m_aHost), rStart[i]["host"]);
			json_copy_string(Client(ID)->m_aLocation, sizeof(Client(ID)->m_aLocation), rStart[i]["location"]);
			json_copy_string(Client(ID)->m_aPassword, sizeof(Client(ID)->m_aPassword), rStart[i]["password"]);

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

	// tell clients to reload the page
	m_JSONUpdateThreadData.m_ReloadRequired = 2;

	return 0;
}

void CMain::StartBotThread(void *pBot)
{
    MessageBot *pBotLocal = (MessageBot*)pBot;
    //start msg bot
    pBotLocal->startBot();
}

int CMain::Run()
{
	if(m_Server.Init(this, m_Config.m_aBindAddr, m_Config.m_Port))
		return 1;

	if(ReadConfig())
		return 1;

    void *BotThread = thread_create_ex(StartBotThread, &m_msgBot);

	// Start JSON Update Thread
	m_JSONUpdateThreadData.m_ReloadRequired = 2;
	m_JSONUpdateThreadData.pClients = m_aClients;
	m_JSONUpdateThreadData.pConfig = &m_Config;
	m_JSONUpdateThreadData.pMsgBot = &m_msgBot;
	m_JSONUpdateThreadData.pClientsMutex = &m_ClientsMutex;
	void *LoadThread = thread_create_ex(JSONUpdateThread, &m_JSONUpdateThreadData);
	//thread_detach(LoadThread);
    
	while(gs_Running)
	{
		if(gs_ReloadConfig)
		{
			gs_ReloadConfig = 0;
			if(ReadConfig())
				dbg_msg("main", "Reload failed, keeping previous configuration.");
			else
				m_Server.NetBan()->UnbanAll();
		}

		m_Server.Update();

		// wait for incomming data
		net_socket_read_wait(*m_Server.Network()->Socket(), 10);
	}

	dbg_msg("server", "Closing.");
	m_Server.Network()->Close();
	m_msgBot.Stop();
    thread_wait(BotThread);
	thread_wait(LoadThread);

	return 0;
}

int main(int argc, const char *argv[])
{
	int RetVal;
	dbg_logger_stdout();

	#if defined(CONF_FAMILY_UNIX)
		signal(SIGINT, ExitFunc);
		signal(SIGTERM, ExitFunc);
		signal(SIGQUIT, ExitFunc);
		signal(SIGHUP, ReloadFunc);
		signal(SIGPIPE, SIG_IGN);
	#endif

	char aUsage[128];
	CConfig Config;
	str_format(aUsage, sizeof(aUsage), "%s [options]", argv[0]);
	const char *pConfigFile = 0;
	const char *pWebDir = 0;
	const char *pBindAddr = 0;

	struct argparse_option aOptions[] = {
		OPT_HELP(),
		OPT_BOOLEAN('v', "verbose", &Config.m_Verbose, "Verbose output", 0),
		OPT_STRING('c', "config", &pConfigFile, "Config file to use", 0),
		OPT_STRING('d', "web-dir", &pWebDir, "Location of the web directory", 0),
		OPT_STRING('b', "bind", &pBindAddr, "Bind to address", 0),
		OPT_INTEGER('p', "port", &Config.m_Port, "Listen on port", 0),
		OPT_END(),
	};
	struct argparse Argparse;
	argparse_init(&Argparse, aOptions, aUsage, 0);
	argc = argparse_parse(&Argparse, argc, argv);

	if(pConfigFile)
		str_copy(Config.m_aConfigFile, pConfigFile, sizeof(Config.m_aConfigFile));
	if(pWebDir)
		str_copy(Config.m_aWebDir, pWebDir, sizeof(Config.m_aWebDir));
	if(pBindAddr)
		str_copy(Config.m_aBindAddr, pBindAddr, sizeof(Config.m_aBindAddr));

	if(Config.m_aWebDir[strlen(Config.m_aWebDir)-1] != '/')
		str_append(Config.m_aWebDir, "/", sizeof(Config.m_aWebDir));
	if(!fs_is_dir(Config.m_aWebDir))
	{
		dbg_msg("main", "ERROR: Can't find web directory: %s", Config.m_aWebDir);
		return 1;
	}

	char aTmp[1024];
	str_format(aTmp, sizeof(aTmp), "%s%s", Config.m_aWebDir, Config.m_aJSONFile);
	str_copy(Config.m_aJSONFile, aTmp, sizeof(Config.m_aJSONFile));

	CMain Main(Config);
	RetVal = Main.Run();

	return RetVal;
}
