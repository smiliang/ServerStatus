#include <system.h>
#include "netban.h"
#include "network.h"
#include "main.h"
#include "server.h"
#include <cstring>
#include <openssl/crypto.h>
#include <openssl/evp.h>

static bool SecureEqual(const char *a, const char *b)
{
	if(!a || !b)
		return false;
	size_t LenA = strlen(a);
	size_t LenB = strlen(b);
	if(LenA != LenB)
		return false;
	return CRYPTO_memcmp(a, b, LenA) == 0;
}

static int HexValue(char c)
{
	if(c >= '0' && c <= '9')
		return c - '0';
	if(c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if(c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool ParseHex(const char *pHex, int HexLen, unsigned char *pOut, int OutLen)
{
	if(HexLen != OutLen * 2)
		return false;
	for(int i = 0; i < OutLen; ++i)
	{
		int Hi = HexValue(pHex[i * 2]);
		int Lo = HexValue(pHex[i * 2 + 1]);
		if(Hi < 0 || Lo < 0)
			return false;
		pOut[i] = static_cast<unsigned char>((Hi << 4) | Lo);
	}
	return true;
}

/* Stored form: $sha256$<32 hex chars of salt>$<64 hex chars of SHA-256(salt || password)>. */
static bool VerifyHashedPassword(const char *pStored, const char *pSupplied)
{
	if(str_length(pStored) != 105 || str_comp_num(pStored, "$sha256$", 8) != 0
		|| pStored[7] != '$' || pStored[40] != '$')
		return false;
	unsigned char aSalt[16];
	unsigned char aExpected[32];
	if(!ParseHex(pStored + 8, 32, aSalt, sizeof(aSalt))
		|| !ParseHex(pStored + 41, 64, aExpected, sizeof(aExpected)))
		return false;
	unsigned char aComputed[32];
	EVP_MD_CTX *pCtx = EVP_MD_CTX_new();
	if(!pCtx)
		return false;
	bool Ok = EVP_DigestInit_ex(pCtx, EVP_sha256(), 0) == 1
		&& EVP_DigestUpdate(pCtx, aSalt, sizeof(aSalt)) == 1
		&& EVP_DigestUpdate(pCtx, pSupplied, strlen(pSupplied)) == 1;
	unsigned int OutLen = 0;
	if(Ok)
		Ok = EVP_DigestFinal_ex(pCtx, aComputed, &OutLen) == 1 && OutLen == sizeof(aComputed);
	EVP_MD_CTX_free(pCtx);
	return Ok && CRYPTO_memcmp(aComputed, aExpected, sizeof(aComputed)) == 0;
}

static bool VerifyPassword(const char *pStored, const char *pSupplied)
{
	if(!pStored || !pSupplied)
		return false;
	if(str_comp_num(pStored, "$sha256$", 8) == 0)
		return VerifyHashedPassword(pStored, pSupplied);
	return SecureEqual(pStored, pSupplied);
}

int CServer::NewClientCallback(int ClientID, void *pUser)
{
	CServer *pThis = (CServer *)pUser;

	char aAddrStr[NETADDR_MAXSTRSIZE];
	net_addr_str(pThis->m_Network.ClientAddr(ClientID), aAddrStr, sizeof(aAddrStr), true);
	if(pThis->Main()->Config()->m_Verbose)
		dbg_msg("server", "Connection accepted. ncid=%d addr=%s'", ClientID, aAddrStr);

	pThis->m_aClients[ClientID].m_State = CClient::STATE_CONNECTED;
	pThis->m_aClients[ClientID].m_TimeConnected = time_get();
	pThis->m_Network.Send(ClientID, "Authentication required:");

	return 0;
}

int CServer::DelClientCallback(int ClientID, const char *pReason, void *pUser)
{
	CServer *pThis = (CServer *)pUser;

	char aAddrStr[NETADDR_MAXSTRSIZE];
	net_addr_str(pThis->m_Network.ClientAddr(ClientID), aAddrStr, sizeof(aAddrStr), true);
	if(pThis->Main()->Config()->m_Verbose)
		dbg_msg("server", "Client dropped. ncid=%d addr=%s reason='%s'", ClientID, aAddrStr, pReason);

	if(pThis->m_aClients[ClientID].m_State == CClient::STATE_AUTHED)
		pThis->Main()->OnDelClient(ClientID);
	pThis->m_aClients[ClientID].m_State = CClient::STATE_EMPTY;

	return 0;
}

int CServer::Init(CMain *pMain, const char *Bind, int Port)
{
	m_pMain = pMain;
	m_NetBan.Init();

	for(int i = 0; i < NET_MAX_CLIENTS; i++)
		m_aClients[i].m_State = CClient::STATE_EMPTY;
	mem_zero(m_aFailedAuth, sizeof(m_aFailedAuth));

	m_Ready = false;

	if(Port == 0)
	{
		dbg_msg("server", "Will not bind to port 0.");
		return 1;
	}

	NETADDR BindAddr;
	if(Bind[0] && net_host_lookup(Bind, &BindAddr, NETTYPE_ALL) == 0)
	{
		// got bindaddr
		BindAddr.type = NETTYPE_ALL;
		BindAddr.port = Port;
	}
	else
	{
		mem_zero(&BindAddr, sizeof(BindAddr));
		BindAddr.type = NETTYPE_ALL;
		BindAddr.port = Port;
	}

	if(m_Network.Open(BindAddr, &m_NetBan))
	{
		m_Network.SetCallbacks(NewClientCallback, DelClientCallback, this);
		m_Ready = true;
		dbg_msg("server", "Bound to %s:%d", Bind, Port);
		return 0;
	}
	else
		dbg_msg("server", "Couldn't open socket. Port (%d) might already be in use.", Port);

	return 1;
}

void CServer::RecordFailedAuth(const NETADDR *pAddr)
{
	int64 Now = time_get();
	int Slot = -1;
	int Oldest = 0;
	for(int i = 0; i < NET_MAX_CLIENTS; ++i)
	{
		if(m_aFailedAuth[i].m_Active && net_addr_comp(&m_aFailedAuth[i].m_Addr, pAddr) == 0)
		{
			Slot = i;
			break;
		}
		if(!m_aFailedAuth[i].m_Active && Slot == -1)
			Slot = i;
		else if(m_aFailedAuth[i].m_Active && m_aFailedAuth[i].m_FirstFailure < m_aFailedAuth[Oldest].m_FirstFailure)
			Oldest = i;
	}
	if(Slot == -1)
		Slot = Oldest;
	CFailedAuth *pEntry = &m_aFailedAuth[Slot];
	if(!pEntry->m_Active || Now - pEntry->m_FirstFailure > 300 * time_freq())
	{
		pEntry->m_Addr = *pAddr;
		pEntry->m_Count = 1;
		pEntry->m_FirstFailure = Now;
		pEntry->m_Active = true;
		return;
	}
	++pEntry->m_Count;
	int BanSeconds = 0;
	if(pEntry->m_Count >= 10)
		BanSeconds = 1800;
	else if(pEntry->m_Count >= 6)
		BanSeconds = 300;
	else if(pEntry->m_Count >= 3)
		BanSeconds = 60;
	if(BanSeconds > 0)
	{
		m_NetBan.BanAddr(pAddr, BanSeconds, "Too many failed authentication attempts.");
		pEntry->m_Active = false;
	}
}

void CServer::ClearFailedAuth(const NETADDR *pAddr)
{
	for(int i = 0; i < NET_MAX_CLIENTS; ++i)
	{
		if(m_aFailedAuth[i].m_Active && net_addr_comp(&m_aFailedAuth[i].m_Addr, pAddr) == 0)
			m_aFailedAuth[i].m_Active = false;
	}
}

void CServer::Update()
{
	if(!m_Ready)
		return;

	m_NetBan.Update();
	m_Network.Update();

	char aBuf[NET_MAX_PACKETSIZE];
	int ClientID;

	while(m_Network.Recv(aBuf, (int)(sizeof(aBuf))-1, &ClientID))
	{
		dbg_assert(m_aClients[ClientID].m_State != CClient::STATE_EMPTY, "Got message from empty slot.");
		if(m_aClients[ClientID].m_State == CClient::STATE_CONNECTED)
		{
			std::lock_guard<std::recursive_mutex> Lock(Main()->ClientsMutex());
			int ID = -1;
			char aUsername[128] = {0};
			char aPassword[128] = {0};
			const char *pTmp;

			if(!(pTmp = str_find(aBuf, ":"))
				|| (unsigned)(pTmp - aBuf) >= sizeof(aUsername) || (unsigned)(str_length(pTmp) - 1) >= sizeof(aPassword))
			{
				RecordFailedAuth(m_Network.ClientAddr(ClientID));
				m_Network.Drop(ClientID, "Fuck off.");
				continue;
			}

			str_copy(aUsername, aBuf, pTmp - aBuf + 1);
			str_copy(aPassword, pTmp + 1, sizeof(aPassword));
			if(!*aUsername || !*aPassword)
			{
				RecordFailedAuth(m_Network.ClientAddr(ClientID));
				m_Network.Drop(ClientID, "Username and password must not be blank.");
				continue;
			}

			for(int i = 0; i < NET_MAX_CLIENTS; i++)
			{
				if(!Main()->Client(i)->m_Active || Main()->Client(i)->m_Disabled)
					continue;

				if(SecureEqual(Main()->Client(i)->m_aUsername, aUsername) && VerifyPassword(Main()->Client(i)->m_aPassword, aPassword))
					ID = i;
			}

			if(ID == -1)
			{
				RecordFailedAuth(m_Network.ClientAddr(ClientID));
				m_Network.Drop(ClientID, "Wrong username and/or password.");
			}
			else if(Main()->Client(ID)->m_ClientNetID != -1)
			{
				m_Network.Drop(ClientID, "Only one connection per user allowed.");
			}
			else
			{
				ClearFailedAuth(m_Network.ClientAddr(ClientID));
				m_aClients[ClientID].m_State = CClient::STATE_AUTHED;
				m_aClients[ClientID].m_LastReceived = time_get();
				m_Network.Send(ClientID, "Authentication successful. Access granted.");

				if(m_Network.ClientAddr(ClientID)->type == NETTYPE_IPV4)
					m_Network.Send(ClientID, "You are connecting via: IPv4");
				else if(m_Network.ClientAddr(ClientID)->type == NETTYPE_IPV6)
					m_Network.Send(ClientID, "You are connecting via: IPv6");

				if(Main()->Config()->m_Verbose)
					dbg_msg("server", "ncid=%d authed", ClientID);
				Main()->OnNewClient(ClientID, ID);
			}
		}
		else if(m_aClients[ClientID].m_State == CClient::STATE_AUTHED)
		{
			m_aClients[ClientID].m_LastReceived = time_get();
			if(Main()->Config()->m_Verbose)
				dbg_msg("server", "ncid=%d cmd='%s'", ClientID, aBuf);

			if(str_comp(aBuf, "logout") == 0)
				m_Network.Drop(ClientID, "Logout. Bye Bye ~");
			else
				Main()->HandleMessage(ClientID, aBuf);
		}
	}

	for(int i = 0; i < NET_MAX_CLIENTS; ++i)
	{
		if(m_aClients[i].m_State == CClient::STATE_CONNECTED &&
			time_get() > m_aClients[i].m_TimeConnected + 5 * time_freq())
		{
			m_Network.Drop(i, "Authentication timeout.");
		}
		else if(m_aClients[i].m_State == CClient::STATE_AUTHED &&
			time_get() > m_aClients[i].m_LastReceived + 60 * time_freq())
			m_Network.Drop(i, "Timeout.");
	}
}

void CServer::Send(int ClientID, const char *pLine)
{
	if(!m_Ready)
		return;

	if(ClientID == -1)
	{
		for(int i = 0; i < NET_MAX_CLIENTS; i++)
		{
			if(m_aClients[i].m_State == CClient::STATE_AUTHED)
				m_Network.Send(i, pLine);
		}
	}
	else if(ClientID >= 0 && ClientID < NET_MAX_CLIENTS && m_aClients[ClientID].m_State == CClient::STATE_AUTHED)
		m_Network.Send(ClientID, pLine);
}

void CServer::Shutdown()
{
	if(!m_Ready)
		return;

	m_Network.Close();
}
