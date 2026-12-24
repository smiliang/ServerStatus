#include "message.h"
#include "system.h"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <inttypes.h>
#include <string>

const int offlineMsgDelay = 120;
const int msgInterval = 300;

static bool SecureEqual(const std::string &a, const std::string &b)
{
	if(a.size() != b.size())
		return false;
	unsigned char Diff = 0;
	for(size_t i = 0; i < a.size(); ++i)
		Diff |= static_cast<unsigned char>(a[i] ^ b[i]);
	return Diff == 0;
}

ClientObserver::ClientObserver()
{
    mem_zero(this, sizeof(*this));
}

void ClientObserver::setUsername(char *username)
{
    str_copy(m_aUsername, username, sizeof(m_aUsername));
}

void ClientObserver::setConnected(bool connected)
{
    m_Connected = connected;
}

void ClientObserver::setIpv4Online(bool online)
{
    m_Online4 = online;
}

void ClientObserver::setIpv6Online(bool online)
{
    m_Online6 = online;
}

void ClientObserver::setDisableIPv6Msg(bool disabled)
{
    m_disableIPv6Msg = disabled;
}

void ClientObserver::setDisableAllMsg(bool disabled)
{
    m_disableAllMsg = disabled;
}

void ClientObserver::setCPU(int cpu)
{
    m_CPU = cpu;
    if (cpu > 89 && m_CPUMonitorTime == 0)
    {
        m_CPUMonitorTime = time_timestamp();//now
    }
    if (cpu > 89) {
        if (cpu > m_CPUMax) {
            m_CPUMax = cpu;
        }
    }
    else if(cpu < 90)
    {
        m_CPUMax = 0;
        m_CPUMonitorTime = 0;
    }
}

void ClientObserver::shouldSendMsg()
{
    if (m_disableAllMsg)
    {
        return;
    }

    int msgType = MSG_CLIENT_UNKNOWN;
    if (!m_Connected)
    {
        if (0 == m_lostConnectionTime)
        {
            m_lostConnectionTime = time_timestamp();
        }
        else if (time_timestamp() - m_lostConnectionTime > offlineMsgDelay)
        {//remind after 2 minutes to prevent continuous alert on unstable network
            msgType = MSG_CLIENT_OFFLINE;
        }
    }
    else if(m_Connected && m_lostConnectionTime > 0)
    {
        if (time_timestamp() - m_lostConnectionTime > offlineMsgDelay)
        {
            msgType = MSG_CLIENT_ONLINE;
        }
        m_lostConnectionTime = 0;
    }
    else if(!m_Online4)
    {
        if (0 == m_offline4Time)
        {
            m_offline4Time = time_timestamp();
        }
        else if(time_timestamp() - m_offline4Time > offlineMsgDelay)
        {
            msgType = MSG_CLIENT_IPv4OFFLINE;
        }
    }
    else if(m_Online4 && m_offline4Time > 0)
    {
        if (time_timestamp() - m_offline4Time > offlineMsgDelay)
        {
            msgType = MSG_CLIENT_IPv4ONLINE;
        }
        m_offline4Time = 0;
    }
    else if (!m_disableIPv6Msg && !m_Online6)
    {
        double now = time_timestamp();
        if (0 == m_offline6Time)
        {
            m_offline6Time = now;
        }
        else if(now - m_offline6Time > offlineMsgDelay && now - m_offline6Time < (offlineMsgDelay + 2*msgInterval + 10))
        {
            msgType = MSG_CLIENT_IPv6OFFLINE;
        }
    }
    else if(!m_disableIPv6Msg && m_Online6 && m_offline6Time > 0)
    {
        if (time_timestamp() - m_offline6Time > offlineMsgDelay)
        {
            msgType = MSG_CLIENT_IPv6ONLINE;
        }
        m_offline6Time = 0;
    }
    if (MSG_CLIENT_UNKNOWN == msgType && m_CPU > 89 && m_CPUMonitorTime > 0)
    {
        if (time_timestamp() - m_CPUMonitorTime > 180) {//Cpu heavy load over 180s.
            msgType = MSG_CLIENT_CPUOVERLOAD;
        }
    }

    if (MSG_CLIENT_UNKNOWN == msgType)
    {
        m_msgType = MSG_CLIENT_UNKNOWN;
        m_msgTime = 0;
        m_msgNum = 0;
    }
    else
    {
        if (msgType != m_msgType) {
            m_msgType = msgType;
            m_msgTime = time_timestamp();
            m_msgNum = 1;
            
            genMsg();
        }
        else {
            if (m_msgNum < 3)
            {//same msg limit to 3.
                int now = time_timestamp();
                if (now - m_msgTime > m_msgNum*msgInterval)
                {//remind every msgInterval*m_msgNum seconds.
                    m_msgTime = now;
                    ++m_msgNum;
                    
                    genMsg();
                }
            }
        }
    }
}

void ClientObserver::genMsg()
{
    if (MSG_CLIENT_UNKNOWN == m_msgType) {
        memset(m_aMsg, 0, sizeof(m_aMsg));
        return;
    }
    if (MSG_CLIENT_ONLINE == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s is online now.", m_aUsername);
    }
    else if (MSG_CLIENT_OFFLINE == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s is offline now.", m_aUsername);
    }
    else if (MSG_CLIENT_IPv4ONLINE == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s IPv4 is online now.", m_aUsername);
    }
    else if (MSG_CLIENT_IPv4OFFLINE == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s IPv4 is offline now.", m_aUsername);
    }
    else if (MSG_CLIENT_IPv6ONLINE == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s IPv6 is online now.", m_aUsername);
    }
    else if (MSG_CLIENT_IPv6OFFLINE == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s IPv6 is offline now.", m_aUsername);
    }
    else if (MSG_CLIENT_CPUOVERLOAD == m_msgType)
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s cpu overload, max cpu %d.", m_aUsername, m_CPUMax);
    }
    else
    {
        str_format(m_aMsg, sizeof(m_aMsg), "Node %s msgtype error %d.", m_aUsername, m_msgType);
    }
}

void ClientObserver::resetMsg()
{
    memset(m_aMsg, 0, sizeof(m_aMsg));
}

MessageBot::MessageBot()
    : m_bot(0), m_chatId(0), m_Stop(false)
{
}

MessageBot::~MessageBot()
{
	delete m_bot;
}

bool MessageBot::setChatId(int64_t chatId)
{
    m_chatId.store(chatId);
    
    constexpr const char *chatIdFileName = "chatId";
    IOHANDLE file = io_open(chatIdFileName, IOFLAG_WRITE);
    if (!file) {
        return false;
    }
    char aBuff[16];
    str_format(aBuff, sizeof(aBuff), "%" PRId64 "", chatId);
    io_write(file, aBuff, str_length(aBuff));
    io_flush(file);
    io_close(file);
    return true;
}

void MessageBot::readChatId()
{
    constexpr const char *chatIdFileName = "chatId";
    IOHANDLE file = io_open(chatIdFileName, IOFLAG_READ);
    if (!file) {
        dbg_msg("Bot", "Couldn't open %s", chatIdFileName);
        return;
    }
    int fileSize = (int)io_length(file);
    if(fileSize <= 0)
    {
        io_close(file);
        return;
    }
    char *pFileData = (char *)malloc(fileSize + 1);
    if(!pFileData)
    {
        io_close(file);
        return;
    }
    if(io_read(file, pFileData, fileSize) != (unsigned)fileSize)
    {
        io_close(file);
        free(pFileData);
        return;
    }
    pFileData[fileSize] = 0;
    io_close(file);
    
    int64_t i = 0;
    char c = 0;
    int scanned = sscanf(pFileData, "%" SCNd64 "%c", &i, &c);
    if (scanned == 1 && i > 0)
    {
        m_chatId.store(i);
        dbg_msg("Bot", "readChatId suc.");
    }
    else
    {
        dbg_msg("Bot", "readChatId failed. %c %d", c, i);
    }
    free(pFileData);
}

static bool SleepInterruptible(const std::atomic<bool> &Stop, int Milliseconds)
{
    while (Milliseconds > 0 && !Stop.load())
    {
        int Chunk = Milliseconds > 100 ? 100 : Milliseconds;
        thread_sleep(Chunk);
        Milliseconds -= Chunk;
    }
    return !Stop.load();
}

void MessageBot::startBot()
{
    readChatId();
    
    const char *pBotToken = getenv("SERVERSTATUS_BOT_TOKEN");
    const char *pChatPasswd = getenv("SERVERSTATUS_CHAT_PASSWD");
    if(!pBotToken || !*pBotToken || !pChatPasswd || !*pChatPasswd)
    {
        dbg_msg("Bot", "Telegram disabled: set SERVERSTATUS_BOT_TOKEN and SERVERSTATUS_CHAT_PASSWD.");
        return;
    }
    const std::string ChatPasswd(pChatPasswd);

    TgBot::TgLongPoll *pLongPoll = nullptr;
    bool bHandlersRegistered = false;
    int BackoffMs = 1000;
    while (!m_Stop.load()) {
        try {
            if (!m_bot)
                m_bot = new TgBot::Bot(pBotToken);
            if (!bHandlersRegistered) {
                m_bot->getEvents().onCommand("start", [&](TgBot::Message::Ptr message) {
                    if (!message->chat)
                        return;
                    m_bot->getApi().sendMessage(message->chat->id, "Hi!");
                });
                m_bot->getEvents().onAnyMessage([&](TgBot::Message::Ptr message) {
                    if (!message->chat)
                        return;
                    const std::string Text = message->text.value_or("");
                    if (Text.rfind("/start", 0) == 0) {
                        return;
                    }
                    if (Text.rfind("passwd ", 0) == 0) {
                        if (SecureEqual(Text.substr(7), ChatPasswd)) {
                            if (setChatId(message->chat->id))
                            {
                                m_bot->getApi().sendMessage(message->chat->id, "Connection succeeded.");
                            }
                            else {
                                m_bot->getApi().sendMessage(message->chat->id, "Temporary connection.");
                            }
                        }
                        return;
                    }
                    int64_t ChatId = m_chatId.load();
                    if (ChatId > 0 && message->chat->id == ChatId) {
                        m_bot->getApi().sendMessage(ChatId, "The Connection is alive.");
                    }
                });
                bHandlersRegistered = true;
            }

            dbg_msg("Bot username: %s", m_bot->getApi().getMe()->username.value_or("").c_str());
            if (!pLongPoll)
                pLongPoll = new TgBot::TgLongPoll(*m_bot, 100, 1);
            while (!m_Stop.load()) {
                dbg_msg("Bot", "Long poll started");
                pLongPoll->start();
                BackoffMs = 1000;
            }
            break;
        } catch (const std::exception &e) {
            dbg_msg("Bot", "error: %s - retrying in %d ms", e.what(), BackoffMs);
            if (!SleepInterruptible(m_Stop, BackoffMs))
                break;
            BackoffMs = BackoffMs * 2 > 30000 ? 30000 : BackoffMs * 2;
        } catch (...) {
            dbg_msg("Bot", "unknown error - retrying in %d ms", BackoffMs);
            if (!SleepInterruptible(m_Stop, BackoffMs))
                break;
            BackoffMs = BackoffMs * 2 > 30000 ? 30000 : BackoffMs * 2;
        }
    }
    delete pLongPoll;
}

void MessageBot::sendMessage(char *msg)
{
    int64_t ChatId = m_chatId.load();
    if (!m_bot || ChatId < 1) {
        dbg_msg("Bot", "chatId not exist, msg discard %s", msg);
        return;
    }
    try {
        m_bot->getApi().sendMessage(ChatId, std::string(msg));
    } catch (const std::exception &e) {
        dbg_msg("Bot", "sendMessage error: %s", e.what());
    } catch (...) {
        dbg_msg("Bot", "sendMessage error: unknown exception");
    }
}
