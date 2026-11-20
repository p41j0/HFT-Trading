//+------------------------------------------------------------------+
//|                                               MqlPriceFeeder.mq5 |
//|  HFT Platform — MT5 slow-leg price feeder EA                     |
//|                                                                  |
//|  Streams MT5 Top-of-Book quotes over TCP to the platform's       |
//|  TcpSource (MQL5 sockets are TCP-only, so no UDP here).          |
//|  One FIX-style frame per tick, '|' separators, '\n' terminator:  |
//|                                                                  |
//|    35=W|55=EURUSD|132=1.08450|133=1.08455|60=20261120-10:15:30   |
//|                                                                  |
//|  Platform side (hft_mvp, mode "hftfeed") parses this with the    |
//|  same FixMarketDataParser as the hftfeed fast leg and feeds it   |
//|  to the 2-leg momentum arbitrage strategy as the slow venue.     |
//|                                                                  |
//|  Setup: attach to any MT5 chart, allow "Algorithmic trading",    |
//|  keep hft_mvp running (slow_tcp_port, default 127.0.0.1:20003).  |
//+------------------------------------------------------------------+
#property copyright "HFT Platform MVP"
#property version   "1.00"
#property strict

input string InpHost         = "127.0.0.1"; // Platform host (TcpSource)
input int    InpPort         = 20003;       // TcpSource port (slow_tcp_port)
input int    InpReconnectSec = 5;           // Reconnect delay, seconds

int      g_socket       = INVALID_HANDLE;
datetime g_last_attempt = 0;

int OnInit()
  {
   EventSetTimer(1);              // also try to reconnect while idle
   return(INIT_SUCCEEDED);
  }

void OnDeinit(const int reason)
  {
   Disconnect();
   EventKillTimer();
  }

void Disconnect()
  {
   if(g_socket != INVALID_HANDLE)
     {
      SocketClose(g_socket);
      g_socket = INVALID_HANDLE;
     }
  }

void EnsureConnected()
  {
   if(g_socket != INVALID_HANDLE && SocketIsConnected(g_socket))
      return;
   if(TimeCurrent() - g_last_attempt < InpReconnectSec)
      return;
   g_last_attempt = TimeCurrent();

   Disconnect();
   g_socket = SocketCreate();
   if(g_socket == INVALID_HANDLE)
      return;
   if(!SocketConnect(g_socket, InpHost, InpPort, 3000))
     {
      Print("MqlPriceFeeder: connect to ", InpHost, ":", InpPort,
            " failed err=", GetLastError());
      SocketClose(g_socket);
      g_socket = INVALID_HANDLE;
     }
  }

string FixTimestamp(const datetime t)
  {
   MqlDateTime dt;
   TimeToStruct(t, dt);
   return StringFormat("%04d%02d%02d-%02d:%02d:%02d",
                       dt.year, dt.mon, dt.day, dt.hour, dt.min, dt.sec);
  }

void SendQuote()
  {
   const double bid = SymbolInfoDouble(_Symbol, SYMBOL_BID);
   const double ask = SymbolInfoDouble(_Symbol, SYMBOL_ASK);
   if(bid <= 0.0 || ask <= 0.0)
      return;

   const string line = StringFormat(
      "35=W|55=%s|132=%s|133=%s|60=%s\n",
      _Symbol,
      DoubleToString(bid, _Digits),
      DoubleToString(ask, _Digits),
      FixTimestamp(TimeGMT()));

   uchar bytes[];
   const int len = StringToCharArray(line, bytes, 0, WHOLE_ARRAY, CP_UTF8) - 1;
   if(len > 0)
      SocketSend(g_socket, bytes, len);
  }

void OnTick()
  {
   EnsureConnected();
   if(g_socket != INVALID_HANDLE)
      SendQuote();
  }

void OnTimer()
  {
   EnsureConnected(); // retry while the market is quiet
  }
