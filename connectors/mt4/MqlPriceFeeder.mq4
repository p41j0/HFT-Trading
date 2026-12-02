//+------------------------------------------------------------------+
//|                                               MqlPriceFeeder.mq4 |
//|  HFT Platform - MT4 slow-leg price feeder EA                     |
//|                                                                  |
//|  MQL4 has no native SocketCreate/SocketConnect API. This EA uses |
//|  the Windows system WinSock library (ws2_32.dll) through MQL4    |
//|  imports. It is still a local TCP client: no third-party DLL,    |
//|  no HTTP, no file bridge.                                         |
//|                                                                  |
//|  REQUIRED TERMINAL OPTION: Tools -> Options -> Expert Advisors   |
//|  -> "Allow DLL imports". Without it OnInit() refuses to run.     |
//|                                                                  |
//|  Streams MT4 Top-of-Book quotes over TCP to the platform TcpSource|
//|  with the same one-line wire format as the MQL5 feeder:           |
//|                                                                  |
//|    35=W|55=EURUSD|132=1.08450|133=1.08455|60=20261120-10:15:30   |
//|                                                                  |
//|  Setup: attach to the symbol chart, allow algorithmic trading,   |
//|  keep hft_mvp running with the slow TcpSource on InpPort.         |
//+------------------------------------------------------------------+
#property copyright "HFT Platform MVP"
#property version   "1.00"
#property strict
#property description "MT4 slow-leg quote feeder (WinSock, allow DLL imports)"

#import "ws2_32.dll"
int    WSAStartup(ushort wVersionRequested, uchar &lpWSAData[]);
int    WSACleanup(void);
int    socket(int af, int type, int protocol);
int    connect(int s, uchar &name[], int namelen);
int    send(int s, uchar &buf[], int len, int flags);
int    closesocket(int s);
int    WSAGetLastError(void);
uint   inet_addr(string cp);
ushort htons(ushort hostshort);
#import

input string InpHost          = "127.0.0.1"; // Platform host (loopback expected)
input int    InpPort          = 20003;       // TcpSource port (slow_tcp_port)
input int    InpReconnectSec  = 5;           // Reconnect delay, seconds
input string InpSymbolOverride = "";         // Feed this instead of chart symbol ("" = chart)

int      g_socket       = -1;
bool     g_wsa_ready    = false;
uint     g_last_attempt = 0;
string   g_feed_symbol  = "";

//+------------------------------------------------------------------+
int OnInit()
  {
   if(!MQLInfoInteger(MQL_DLLS_ALLOWED))
     {
      Print("MqlPriceFeeder: DLL imports are disabled. Enable Tools -> "
            "Options -> Expert Advisors -> Allow DLL imports.");
      return(INIT_FAILED);
     }
   g_feed_symbol = (InpSymbolOverride != "" ? InpSymbolOverride : _Symbol);
   if(MarketInfo(g_feed_symbol, MODE_POINT) <= 0.0)
     {
      Print("MqlPriceFeeder: symbol '", g_feed_symbol,
            "' is not in MarketInfo; select it in Market Watch first");
      return(INIT_PARAMETERS_INCORRECT);
     }
   if(!WsaInit())
     {
      PrintFormat("MqlPriceFeeder: WSAStartup failed err=%d",
                  WSAGetLastError());
      return(INIT_FAILED);
     }

   EventSetTimer(1);              // reconnect while the market is quiet
   return(INIT_SUCCEEDED);
  }

//+------------------------------------------------------------------+
void OnDeinit(const int reason)
  {
   Disconnect();
   EventKillTimer();
   if(g_wsa_ready)
      WSACleanup();
   g_wsa_ready = false;
  }

//+------------------------------------------------------------------+
bool WsaInit()
  {
   if(g_wsa_ready) return(true);
   uchar wsa[512];
   ArrayInitialize(wsa, 0);
   if(WSAStartup(0x0202, wsa) != 0)
      return(false);
   g_wsa_ready = true;
   return(true);
  }

//+------------------------------------------------------------------+
void Disconnect()
  {
   if(g_socket >= 0)
     {
      closesocket(g_socket);
      g_socket = -1;
     }
  }

//+------------------------------------------------------------------+
bool Connect()
  {
   Disconnect();
   g_socket = socket(2 /*AF_INET*/, 1 /*SOCK_STREAM*/, 6 /*IPPROTO_TCP*/);
   if(g_socket < 0)
     {
      PrintFormat("MqlPriceFeeder: socket failed err=%d", WSAGetLastError());
      return(false);
     }

   uchar addr[16];
   ArrayInitialize(addr, 0);
   addr[0] = 2;                    // AF_INET, little endian
   addr[1] = 0;
   const ushort port_net = htons((ushort)InpPort);
   addr[2] = (uchar)(port_net & 0xFF);
   addr[3] = (uchar)((port_net >> 8) & 0xFF);

   uint ip = inet_addr(InpHost);
   if(ip == 0xFFFFFFFF)           // INADDR_NONE
     {
      Print("MqlPriceFeeder: InpHost must be an IPv4 literal, got '", InpHost, "'");
      Disconnect();
      return(false);
     }
   // The tested MT4 build failed connect() to loopback with 10051.
   // Pin the documented loopback address to network-order bytes.
   if(InpHost == "127.0.0.1")
      ip = 0x0100007F;
   addr[4] = (uchar)(ip & 0xFF);
   addr[5] = (uchar)((ip >> 8) & 0xFF);
   addr[6] = (uchar)((ip >> 16) & 0xFF);
   addr[7] = (uchar)((ip >> 24) & 0xFF);

   PrintFormat("MqlPriceFeeder: connect addr=%d.%d.%d.%d:%d ip=0x%08X port_net=0x%04X",
               addr[4], addr[5], addr[6], addr[7],
               (int)((addr[2] << 8) | addr[3]), ip, (uint)port_net);
   if(connect(g_socket, addr, 16) != 0)
     {
      PrintFormat("MqlPriceFeeder: connect %s:%d failed err=%d",
                  InpHost, InpPort, WSAGetLastError());
      Disconnect();
      return(false);
     }
   PrintFormat("MqlPriceFeeder: CONNECTED to %s:%d", InpHost, InpPort);
   return(true);
  }

//+------------------------------------------------------------------+
void EnsureConnected()
  {
   if(g_socket >= 0)
      return;
   const uint now = GetTickCount();
   const int delay_sec = (InpReconnectSec > 0 ? InpReconnectSec : 5);
   if(g_last_attempt != 0 &&
      (now - g_last_attempt) < (uint)delay_sec * 1000)
      return;
   g_last_attempt = now;
   if(!WsaInit())
      return;
   Connect();
  }

//+------------------------------------------------------------------+
string FixTimestamp(const datetime t)
  {
   MqlDateTime dt;
   TimeToStruct(t, dt);
   return(StringFormat("%04d%02d%02d-%02d:%02d:%02d",
                        dt.year, dt.mon, dt.day, dt.hour, dt.min, dt.sec));
  }

//+------------------------------------------------------------------+
bool SendLine(const string line)
  {
   if(g_socket < 0)
      return(false);

   uchar bytes[];
   int len = StringToCharArray(line, bytes, 0, WHOLE_ARRAY, CP_UTF8);
   if(len > 0 && bytes[len - 1] == 0)
      len--;
   if(len <= 0)
      return(true);

   const int sent = send(g_socket, bytes, len, 0);
   if(sent <= 0)
     {
      PrintFormat("MqlPriceFeeder: send failed err=%d", WSAGetLastError());
      Disconnect();
      return(false);
     }
   return(true);
  }

//+------------------------------------------------------------------+
void SendQuote()
  {
   const double bid = MarketInfo(g_feed_symbol, MODE_BID);
   const double ask = MarketInfo(g_feed_symbol, MODE_ASK);
   if(bid <= 0.0 || ask <= 0.0)
      return;
   const int digits = (int)MarketInfo(g_feed_symbol, MODE_DIGITS);
   const string line = StringFormat(
      "35=W|55=%s|132=%s|133=%s|60=%s\n",
      g_feed_symbol,
      DoubleToString(bid, digits),
      DoubleToString(ask, digits),
      FixTimestamp(TimeGMT()));
   SendLine(line);
  }

//+------------------------------------------------------------------+
void OnTick()
  {
   EnsureConnected();
   if(g_socket >= 0)
      SendQuote();
  }

//+------------------------------------------------------------------+
void OnTimer()
  {
   EnsureConnected();            // retry while the market is quiet
  }
//+------------------------------------------------------------------+
