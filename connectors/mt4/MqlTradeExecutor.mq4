//+------------------------------------------------------------------+
//|                                             MqlTradeExecutor.mq4 |
//|  HFT Platform - MT4 executor EA (engine -> EA order leg)         |
//|                                                                  |
//|  MQL4 has no native SocketCreate/SocketConnect API. This EA uses |
//|  the Windows system WinSock library (ws2_32.dll) through MQL4    |
//|  imports. It is still a local TCP CLIENT to EaOrderVenue:        |
//|  no third-party DLL, no HTTP, no file bridge.                     |
//|                                                                  |
//|  REQUIRED TERMINAL OPTION: Tools -> Options -> Expert Advisors   |
//|  -> "Allow DLL imports". Without it OnInit() refuses to run.     |
//|                                                                  |
//|  Wire protocol (one command/report per line, '|' separators):    |
//|                                                                  |
//|  ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<pos_ticket>              |
//|  ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<pos_ticket>              |
//|        |POLICY|<magic>|<comment|->|<auto|fok|ioc|return>|        |
//|        <dev_points>|<ttl_ms>[|<LIMIT|STOP|POSTONLY>|<price>]      |
//|  PROTECT|<ticket>|<sl_price>|<tp_price>                          |
//|  CANCEL|<id>                                                    |
//|  AUDIT|<symbol>                                                 |
//|  SPEC|<symbol>                                                  |
//|                                                                  |
//|  REPORT|<id>|<NEW|FILLED|REJECTED|CANCELLED>|<lots>|<price>|     |
//|         <position_ticket>|<position_lots>                        |
//|  POS|<ticket>|<0=buy|1=sell>|<lots>|<price>|<symbol>              |
//|  AUDITEND|<symbol>|<count>|<net>                                 |
//|  SPEC|<symbol>|<digits>|<point>|<min>|<max>|<step>|<stops>|      |
//|       <freeze>|-                                                 |
//|                                                                  |
//|  MT4 differences from the MT5 executor:                         |
//|  - OrderSend is synchronous; success/failure is reported at once |
//|  - no fill-mode selection exists, so only POLICY fill "auto" is |
//|    accepted and SPEC advertises "-" (the engine's Auto fallback) |
//|  - pending fill/cancel is detected by polling open/history orders |
//|  - OnTrade is used instead of OnTradeTransaction                  |
//|                                                                  |
//|  Setup: attach to the symbol chart, allow algorithmic trading,   |
//|  allow DLL imports, keep hft_mvp running with order_venue "ea"   |
//|  and InpPort equal to ea_port.                                    |
//+------------------------------------------------------------------+
#property copyright "HFT Platform MVP"
#property version   "1.00"
#property strict

#import "ws2_32.dll"
int    WSAStartup(ushort wVersionRequested, uchar &lpWSAData[]);
int    WSACleanup();
int    socket(int af, int type, int protocol);
int    connect(int s, uchar &name[], int namelen);
int    send(int s, uchar &buf[], int len, int flags);
int    recv(int s, uchar &buf[], int len, int flags);
int    ioctlsocket(int s, int cmd, uint &argp);
int    closesocket(int s);
int    WSAGetLastError();
uint   inet_addr(string cp);
ushort htons(ushort hostshort);
#import

input string InpHost           = "127.0.0.1"; // Platform host (IPv4 literal)
input int    InpPort           = 21003;       // EaOrderVenue port (ea_port)
input int    InpReconnectSec   = 5;           // Reconnect delay, seconds
input int    InpMaxSlippage    = 10;          // Default deviation, points
input string InpSymbolOverride = "";          // Trade this instead of chart symbol ("" = chart)
input string InpAuthToken      = "";          // Shared token sent as AUTH|token ("" = off)

#define FIONBIO   ((int)0x8004667E)
#define WSAEWOULDBLOCK 10035
#define TRACK_CAP 64
#define RX_LIMIT  65536

int      g_socket        = -1;
// L1: per-command timing for the blank-spot report. Set when an ORDER/CLOSE
// line is parsed; SendReport uses them for acc_dt/deal_dt/acc_px.
uint     g_recv_ms       = 0;
uint     g_req_ms        = 0;
uint     g_send_ms       = 0;   // just before OrderSend/OrderClose (submitted)
double   g_req_px        = 0.0;
bool     g_wsa_ready     = false;
uint     g_last_attempt  = 0;
string   g_trade_symbol  = "";
string   g_rx            = "";
int      g_poll_ticks    = 0;
datetime g_last_unknown  = 0;

long   g_cmd_id[TRACK_CAP];
long   g_ticket[TRACK_CAP];
uint   g_sent_ms[TRACK_CAP];
bool   g_active[TRACK_CAP];
uint   g_expiry_try_ms[TRACK_CAP];  // retry throttle for OrderDelete

// MT4 hedging brokers can close the original ticket and open a new ticket
// for the remaining volume after a partial close. The engine keeps the
// logical ticket it sent; this alias maps it to the current broker ticket.
long   g_alias_from[TRACK_CAP];
long   g_alias_to[TRACK_CAP];
bool   g_alias_active[TRACK_CAP];

void AliasSet(const long from, const long to)
  {
   if(from <= 0 || to <= 0 || from == to)
      return;
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_alias_active[i] && g_alias_from[i] == from)
        {
         g_alias_to[i] = to;
         return;
        }
   for(int i = 0; i < TRACK_CAP; i++)
      if(!g_alias_active[i])
        {
         g_alias_from[i] = from;
         g_alias_to[i] = to;
         g_alias_active[i] = true;
         return;
        }
  }

long AliasResolve(const long t)
  {
   long cur = t;
   for(int guard = 0; guard < TRACK_CAP; guard++)
     {
      bool moved = false;
      for(int i = 0; i < TRACK_CAP; i++)
         if(g_alias_active[i] && g_alias_from[i] == cur)
           {
            cur = g_alias_to[i];
            moved = true;
            break;
           }
      if(!moved)
         break;
     }
   return(cur);
  }

void AliasClear(const long from)
  {
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_alias_active[i] && g_alias_from[i] == from)
         g_alias_active[i] = false;
  }

// Broker ticket -> logical ticket the engine knows. AUDIT must report the
// logical ticket after a partial close moved the remainder to a new ticket,
// or the engine sees a stale logical ticket plus an unknown broker ticket.
long AliasReverse(const long broker_ticket)
  {
   long cur = broker_ticket;
   for(int guard = 0; guard < TRACK_CAP; guard++)
     {
      bool moved = false;
      for(int i = 0; i < TRACK_CAP; i++)
         if(g_alias_active[i] && g_alias_to[i] == cur)
           {
            cur = g_alias_from[i];
            moved = true;
            break;
           }
      if(!moved)
         break;
     }
   return(cur);
  }

bool SendFrame(string line);
void HandleCommand(string line);
void SendReport(long cmd_id, string status, double lots, double price,
                long position_ticket, double position_lots);

//+------------------------------------------------------------------+
bool WsaInit()
  {
   if(g_wsa_ready)
      return(true);
   uchar wsa[512];
   for(int i = 0; i < 512; i++)
      wsa[i] = 0;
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
   g_rx = "";
  }

//+------------------------------------------------------------------+
bool SendFrame(string line)
  {
   if(g_socket < 0)
      return(false);

   uchar bytes[];
   int len = StringToCharArray(line, bytes, 0, WHOLE_ARRAY, CP_UTF8);
   if(len > 0 && bytes[len - 1] == 0)
      len--;
   if(len <= 0)
      return(true);

   int sentTotal = 0;
   int retries = 0;
   while(sentTotal < len)
     {
      uchar chunk[];
      const int left = len - sentTotal;
      ArrayResize(chunk, left);
      for(int i = 0; i < left; i++)
         chunk[i] = bytes[sentTotal + i];
      const int sent = send(g_socket, chunk, left, 0);
      if(sent <= 0)
        {
         const int err = WSAGetLastError();
         if(err == WSAEWOULDBLOCK && retries < 500)
           {
            retries++;
            Sleep(1);
            continue;
           }
         PrintFormat("MqlTradeExecutor: send failed err=%d", err);
         Disconnect();
         return(false);
        }
      sentTotal += sent;
     }
   return(true);
  }

//+------------------------------------------------------------------+
bool Connect()
  {
   Disconnect();
   if(!WsaInit())
      return(false);

   g_socket = socket(2 /*AF_INET*/, 1 /*SOCK_STREAM*/, 6 /*IPPROTO_TCP*/);
   if(g_socket < 0)
     {
      PrintFormat("MqlTradeExecutor: socket failed err=%d",
                  WSAGetLastError());
      return(false);
     }

   uchar addr[16];
   for(int i = 0; i < 16; i++)
      addr[i] = 0;
   addr[0] = 2;                    // AF_INET, little endian
   addr[1] = 0;
   const ushort port_net = htons((ushort)InpPort);
   addr[2] = (uchar)(port_net & 0xFF);
   addr[3] = (uchar)((port_net >> 8) & 0xFF);

   uint ip = inet_addr(InpHost);
   if(ip == 0xFFFFFFFF)         // INADDR_NONE
     {
      Print("MqlTradeExecutor: InpHost must be an IPv4 literal, got '",
            InpHost, "'");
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

   PrintFormat("MqlTradeExecutor: connect addr=%d.%d.%d.%d:%d ip=0x%08X port_net=0x%04X",
               addr[4], addr[5], addr[6], addr[7],
               (int)((addr[2] << 8) | addr[3]), ip, (uint)port_net);
   if(connect(g_socket, addr, 16) != 0)
     {
      PrintFormat("MqlTradeExecutor: connect %s:%d failed err=%d",
                  InpHost, InpPort, WSAGetLastError());
      Disconnect();
      return(false);
     }

   uint nonblocking = 1;
   if(ioctlsocket(g_socket, FIONBIO, nonblocking) != 0)
     {
      PrintFormat("MqlTradeExecutor: FIONBIO failed err=%d",
                  WSAGetLastError());
      Disconnect();
      return(false);
     }
   PrintFormat("MqlTradeExecutor: CONNECTED to %s:%d", InpHost, InpPort);
   if(InpAuthToken != "")
     {
      if(!SendFrame("AUTH|" + InpAuthToken + "\n"))
        {
         Disconnect();
         return(false);
        }
     }
   return(true);
  }

//+------------------------------------------------------------------+
void EnsureConnected()
  {
   if(g_socket >= 0)
      return;

   const uint now = GetTickCount();
   const uint delay_ms = (uint)(InpReconnectSec > 0 ? InpReconnectSec : 1) * 1000;
   if(g_last_attempt != 0 && (now - g_last_attempt) < delay_ms) return;
   g_last_attempt = now;
   Connect();
  }

//+------------------------------------------------------------------+
void ProcessBuffer()
  {
   int guard = 0;
   while(guard < 64)
     {
      guard++;
      const int nl = StringFind(g_rx, "\n", 0);
      if(nl < 0)
         break;
      string line = StringSubstr(g_rx, 0, nl);
      g_rx = StringSubstr(g_rx, nl + 1);
      StringReplace(line, "\r", "");
      if(StringLen(line) > 0)
         HandleCommand(line);
     }
   if(StringLen(g_rx) > RX_LIMIT)
     {
      Print("MqlTradeExecutor: receive buffer overflow - dropped");
      g_rx = "";
     }
  }

//+------------------------------------------------------------------+
void ProcessSocket()
  {
   if(g_socket < 0)                                                       return;
   uchar buf[4096];
   const int got = recv(g_socket, buf, 4096, 0);
   if(got <= 0)
     {
      if(got < 0)
        {
         const int err = WSAGetLastError();
         if(err == WSAEWOULDBLOCK)
            return;
         PrintFormat("MqlTradeExecutor: recv failed err=%d", err);
        }
      else
         Print("MqlTradeExecutor: engine closed the connection");
      Disconnect();
      return;
     }
   for(int i = 0; i < got; i++)
      g_rx += CharToString(buf[i]);
   ProcessBuffer();
  }

//-------------------------------------------------------------------
// Field helpers
//-------------------------------------------------------------------
string g_parts[32];

int SplitFields(const string line)
  {
   int count = 0;
   int start = 0;
   while(count < 32)
     {
      const int bar = StringFind(line, "|", start);
      if(bar < 0)
        {
         g_parts[count] = StringSubstr(line, start);
         count++;
         break;
        }
      g_parts[count] = StringSubstr(line, start, bar - start);
      count++;
      start = bar + 1;
     }
   return(count);
  }

//-------------------------------------------------------------------
// Pending command tracking (FH_RegPipe pattern)
//-------------------------------------------------------------------
int TrackFreeSlot()
  {
   for(int i = 0; i < TRACK_CAP; i++)
      if(!g_active[i])
         return(i);
   return(-1);
  }

int TrackFindCmd(const long cmd_id)
  {
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_active[i] && g_cmd_id[i] == cmd_id)
         return(i);
   return(-1);
  }

int TrackFindTicket(const long ticket)
  {
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_active[i] && g_ticket[i] == ticket)
         return(i);
   return(-1);
  }

void TrackBind(const int slot, const long cmd_id, const long ticket)
  {
   if(slot < 0 || slot >= TRACK_CAP)
      return;
   g_active[slot]  = true;
   g_cmd_id[slot]  = cmd_id;
   g_ticket[slot]  = ticket;
   g_sent_ms[slot] = GetTickCount();
   g_expiry_try_ms[slot] = 0;
  }

void TrackFree(const int slot)
  {
   if(slot < 0 || slot >= TRACK_CAP)
      return;
   g_active[slot]  = false;
   g_cmd_id[slot]  = 0;
   g_ticket[slot] = 0;
   g_sent_ms[slot] = 0;
   g_expiry_try_ms[slot] = 0;
  }

//-------------------------------------------------------------------
// Broker state helpers
//-------------------------------------------------------------------
bool IsTradableSymbol(const string sym)
  {
   if(sym == "")
      return(false);
   return(MarketInfo(sym, MODE_POINT) > 0.0 &&
          MarketInfo(sym, MODE_MINLOT) > 0.0 &&
          MarketInfo(sym, MODE_MAXLOT) > 0.0);
  }

int PriceDigits(const string sym)
  {
   int digits = (int)MarketInfo(sym, MODE_DIGITS);
   if(digits < 0) digits = 0;
   if(digits > 8) digits = 8;
   return(digits);
  }

bool EngineLotsSupported(const double value)
  {
   if(value <= 0.0)
      return(false);
   const double scaled = value * 100.0;
   return(MathAbs(scaled - MathRound(scaled)) < 0.00001);
  }

// Normalize to the broker grid; reject a request that the EA cannot send
// exactly instead of silently increasing risk or rounding it away.
double NormalizeVolume(const string sym, const double lots,
                       double &min_lot, double &max_lot, double &step)
  {
   min_lot = MarketInfo(sym, MODE_MINLOT);
   max_lot = MarketInfo(sym, MODE_MAXLOT);
   step    = MarketInfo(sym, MODE_LOTSTEP);
   if(min_lot <= 0.0) min_lot = 0.01;
   if(max_lot <= 0.0) max_lot = min_lot;
   if(step <= 0.0) step = 0.01;

   double norm = MathFloor(lots / step + 0.5) * step;
   norm = NormalizeDouble(norm, 2);
   if(norm < min_lot || norm > max_lot)
      return(0.0);
   if(MathAbs(norm - lots) > 0.000001)
      return(0.0);
   return(norm);
  }

double ClosePriceFor(const int type, const string sym)
  {
   return(type == OP_BUY ? MarketInfo(sym, MODE_BID)
                         : MarketInfo(sym, MODE_ASK));
  }

bool SelectHistory(const long ticket)
  {
   for(int i = OrdersHistoryTotal() - 1; i >= 0; i--)
     {
      if(!OrderSelect(i, SELECT_BY_POS, MODE_HISTORY))
         continue;
      if((long)OrderTicket() == ticket)
         return(true);
     }
   return(false);
  }

//-------------------------------------------------------------------
// Reports and snapshots
//-------------------------------------------------------------------
void SendReport(const long cmd_id, const string status, const double lots,
                const double price, const long position_ticket,
                const double position_lots)
  {
   if(g_socket < 0)
      return;
   // L1 blank-spot timing. MT4 OrderSend/OrderClose is synchronous but BLOCKS
   // for the broker round trip (the journal shows close->closed ~150 ms). So:
   //   acc_dt  = submit - received   (EA handling before the call)
   //   deal_dt = return - received   (whole call returned / deal known)
   //   blank   = deal_dt - acc_dt    (time the broker call itself took)
   long acc_dt  = 0;
   long deal_dt = 0;
   double accPx = 0.0;
   if(g_recv_ms != 0 && (status == "FILLED" || status == "REJECTED" ||
                         status == "CANCELLED"))
     {
      const uint now = GetTickCount();
      deal_dt = (long)(now - g_recv_ms);
      acc_dt  = g_send_ms >= g_recv_ms ? (long)(g_send_ms - g_recv_ms) : 0;
      accPx   = g_req_px;
     }
   const string frame = "REPORT|" + IntegerToString(cmd_id) + "|" +
                        status + "|" + DoubleToString(lots, 2) + "|" +
                        DoubleToString(price, 8) + "|" +
                        IntegerToString(position_ticket) + "|" +
                        DoubleToString(position_lots, 2) + "|" +
                        IntegerToString(acc_dt) + "|" +
                        IntegerToString(deal_dt) + "|" +
                        DoubleToString(accPx, 8) + "\n";
   SendFrame(frame);
  }

void SendAudit(const string sym)
  {
   if(g_socket < 0 || sym == "")
      return;

   int    count = 0;
   double net   = 0.0;
   string frame = "";
   for(int i = OrdersTotal() - 1; i >= 0; i--)
     {
      if(!OrderSelect(i, SELECT_BY_POS, MODE_TRADES))
         continue;
      if(OrderSymbol() != sym)
         continue;
      const int type = OrderType();
      if(type > OP_SELL)
         continue;
      const double lots = OrderLots();
      count++;
      net += (type == OP_BUY ? lots : -lots);
      const long logical = AliasReverse((long)OrderTicket());
      frame += "POS|" + IntegerToString(logical) + "|" +
               IntegerToString(type) + "|" + DoubleToString(lots, 2) + "|" +
               DoubleToString(OrderOpenPrice(), 8) + "|" + sym + "\n";
     }
   frame += "AUDITEND|" + sym + "|" + IntegerToString(count) + "|" +
            DoubleToString(net, 2) + "\n";
   SendFrame(frame);
  }

void SendSymbolSpec(string sym)
  {
   if(sym == "")
      sym = g_trade_symbol;
   if(!IsTradableSymbol(sym))
     {
      SendFrame("SPECERR|" + sym + "|symbol not found in MT4 MarketInfo\n");
      return;
     }

   const int    digits = (int)MarketInfo(sym, MODE_DIGITS);
   const double point  = MarketInfo(sym, MODE_POINT);
   const double minLot = MarketInfo(sym, MODE_MINLOT);
   const double maxLot = MarketInfo(sym, MODE_MAXLOT);
   double       stepLot = MarketInfo(sym, MODE_LOTSTEP);
   if(stepLot <= 0.0) stepLot = 0.01;
   const int stops  = (int)MarketInfo(sym, MODE_STOPLEVEL);
   const int freeze = (int)MarketInfo(sym, MODE_FREEZELEVEL);

   // The engine stores volume as exact micro-lots (0.01). An MT4 symbol
   // that needs 0.001 lots cannot be driven losslessly over this wire.
   if(minLot < 0.01 || stepLot < 0.01 ||
      !EngineLotsSupported(minLot) || !EngineLotsSupported(maxLot) ||
      !EngineLotsSupported(stepLot))
     {
      SendFrame("SPECERR|" + sym +
                "|volume precision below engine 0.01 micro-lot\n");
      return;
     }

   const string frame = "SPEC|" + sym + "|" + IntegerToString(digits) +
                        "|" + DoubleToString(point, 8) + "|" +
                        DoubleToString(minLot, 2) + "|" +
                        DoubleToString(maxLot, 2) + "|" +
                        DoubleToString(stepLot, 2) + "|" +
                        IntegerToString(stops) + "|" +
                        IntegerToString(freeze) + "|-" + "\n";
   SendFrame(frame);
  }

//-------------------------------------------------------------------
// Market Watch symbol list (additive wire command):
//   LIST|SYMBOLS        engine -> EA
//   SYMBOL|<name>       EA -> engine, one line per visible symbol
//   SYMBOLEND|<count>   EA -> engine, always sent (0 = empty list)
// The engine uses this to offer the terminal's real symbol names (broker
// suffixes included) instead of asking the operator to type them.
//-------------------------------------------------------------------
#define SYMBOL_LIST_CAP 512

void SendSymbolList()
  {
   const int total = SymbolsTotal(true);   // true = Market Watch only
   int sent = 0;
   string frame = "";
   for(int i = 0; i < total && sent < SYMBOL_LIST_CAP; i++)
     {
      const string name = SymbolName(i, true);
      if(name == "")
         continue;
      // '|' and newlines would break the line protocol; a symbol containing
      // them cannot be addressed by the engine anyway.
      if(StringFind(name, "|", 0) >= 0 ||
         StringFind(name, "\n", 0) >= 0 ||
         StringFind(name, "\r", 0) >= 0)
         continue;
      frame += "SYMBOL|" + name + "\n";
      sent++;
      if(sent % 128 == 0)
        {
         SendFrame(frame);
         frame = "";
        }
     }
   frame += "SYMBOLEND|" + IntegerToString(sent) + "\n";
   SendFrame(frame);
   PrintFormat("MqlTradeExecutor: SYMBOL list sent %d/%d (cap %d)",
               sent, total, SYMBOL_LIST_CAP);
  }

//-------------------------------------------------------------------
// Broker-side protective bracket (engine S8)
// PROTECT|<position_ticket>|<sl_price>|<tp_price>
// A zero side leaves the existing level untouched. Prices closer than
// the broker stops level are widened, never silently left impossible.
//-------------------------------------------------------------------
void HandleProtect(const long ticket, const double sl, const double tp)
  {
   if(ticket <= 0 || (sl <= 0.0 && tp <= 0.0))
      return;
   // A partial close may have moved the remainder to a new broker ticket;
   // protect the live ticket while still naming it by the logical one.
   const long actual_ticket = AliasResolve(ticket);
   if(!OrderSelect((int)actual_ticket, SELECT_BY_TICKET, MODE_TRADES))
     {
      PrintFormat("PROTECT %I64d (broker %I64d): position not found",
                  ticket, actual_ticket);
      SendFrame("PROTECTFAIL|" + IntegerToString(ticket) + "|4108|0|0\n");
      return;
     }
   const int type = OrderType();
   if(type > OP_SELL)
     {
      PrintFormat("PROTECT %I64d: not a market position", ticket);
      SendFrame("PROTECTFAIL|" + IntegerToString(ticket) + "|4108|0|0\n");
      return;
     }

   const string sym   = OrderSymbol();
   const int    digs  = PriceDigits(sym);
   const double point = MarketInfo(sym, MODE_POINT);
   const int    stop  = (int)MarketInfo(sym, MODE_STOPLEVEL);
   const double bid   = MarketInfo(sym, MODE_BID);
   const double ask   = MarketInfo(sym, MODE_ASK);
   double newSl = (sl > 0.0) ? NormalizeDouble(sl, digs) : OrderStopLoss();
   double newTp = (tp > 0.0) ? NormalizeDouble(tp, digs) : OrderTakeProfit();

   if(stop > 0 && point > 0.0)
     {
      if(type == OP_BUY)
        {
         const double minSl = NormalizeDouble(bid - stop * point, digs);
         const double minTp = NormalizeDouble(ask + stop * point, digs);
         if(newSl > 0.0 && newSl > minSl) newSl = minSl;
         if(newTp > 0.0 && newTp < minTp) newTp = minTp;
        }
      else
        {
         const double minSl = NormalizeDouble(ask + stop * point, digs);
         const double maxTp = NormalizeDouble(bid - stop * point, digs);
         if(newSl > 0.0 && newSl < minSl) newSl = minSl;
         if(newTp > 0.0 && newTp > maxTp) newTp = maxTp;
        }
      if(newSl < 0.0) newSl = 0.0;
      if(newTp < 0.0) newTp = 0.0;
     }

   const double haveSl = OrderStopLoss();
   const double haveTp = OrderTakeProfit();
   if(MathAbs(newSl - haveSl) < point / 2.0 &&
      MathAbs(newTp - haveTp) < point / 2.0)
     {
      // Already at the requested bracket: confirm it instead of staying
      // silent, so the engine can record the accepted level.
      SendFrame("PROTECTED|" + IntegerToString(ticket) + "|" +
                DoubleToString(haveSl, 8) + "|" +
                DoubleToString(haveTp, 8) + "\n");
      return;
     }

   if(!OrderModify((int)actual_ticket, OrderOpenPrice(), newSl, newTp,
                   0, clrWhite))
     {
      const int err = GetLastError();
      PrintFormat("PROTECT %I64d (broker %I64d) FAILED err=%d",
                  ticket, actual_ticket, err);
      SendFrame("PROTECTFAIL|" + IntegerToString(ticket) + "|" +
                IntegerToString(err) + "|" +
                DoubleToString(newSl, 8) + "|" +
                DoubleToString(newTp, 8) + "\n");
      return;
     }
   PrintFormat("PROTECT %I64d sl=%.8f tp=%.8f", ticket, newSl, newTp);
   SendFrame("PROTECTED|" + IntegerToString(ticket) + "|" +
             DoubleToString(newSl, 8) + "|" +
             DoubleToString(newTp, 8) + "\n");
  }

void HandleCancel(const long cmd_id)
  {
   const int idx = TrackFindCmd(cmd_id);
   if(idx < 0)
     {
      PrintFormat("CANCEL %I64d: no ticket bound", cmd_id);
      return;
     }
   const long ticket = g_ticket[idx];
   const string sym  = g_trade_symbol;

   if(OrderSelect((int)ticket, SELECT_BY_TICKET, MODE_TRADES))
     {
      if(OrderType() <= OP_SELL)
        {
         SendReport(cmd_id, "FILLED", OrderLots(), OrderOpenPrice(),
                    ticket, OrderLots());
         TrackFree(idx);
         return;
        }
      if(!OrderDelete((int)ticket))
        {
         PrintFormat("CANCEL %I64d (ticket %I64d) failed err=%d",
                     cmd_id, ticket, GetLastError());
         return;
        }
      SendReport(cmd_id, "CANCELLED", 0.0,
                 MarketInfo(sym, MODE_BID), ticket, 0.0);
      TrackFree(idx);
      return;
     }

   if(SelectHistory(ticket))
     {
      if(OrderType() <= OP_SELL)
         SendReport(cmd_id, "FILLED", OrderLots(), OrderOpenPrice(),
                    ticket, 0.0);
      else
         SendReport(cmd_id, "CANCELLED", 0.0, OrderClosePrice(),
                    ticket, 0.0);
      TrackFree(idx);
      return;
     }

   // The terminal no longer knows this ticket. Fail closed so the engine
   // does not keep a cancel watchdog alive forever.
   SendReport(cmd_id, "REJECTED", 0.0, 0.0, ticket, 0.0);
   TrackFree(idx);
  }

//-------------------------------------------------------------------
// Market open: MQL4 OrderSend is synchronous. The returned ticket is
// the position ticket; the fill price is OrderOpenPrice().
//-------------------------------------------------------------------
void HandleOpen(const long cmd_id, const string side, const string sym,
                const double lots, const int slip, const string comment,
                const int magic)
  {
   double minLot = 0.0, maxLot = 0.0, step = 0.0;
   const double norm = NormalizeVolume(sym, lots, minLot, maxLot, step);
   if(norm <= 0.0)
     {
      PrintFormat("ORDER %I64d rejected: volume %.2f off broker grid",
                  cmd_id, lots);
      SendReport(cmd_id, "REJECTED", 0.0,
                 MarketInfo(sym, MODE_BID), 0, 0.0);
      return;
     }
   if(!IsTradeAllowed())
     {
      PrintFormat("ORDER %I64d rejected: trading context busy/disabled",
                  cmd_id);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, 0, 0.0);
      return;
     }

   const int    type  = (side == "BUY") ? OP_BUY : OP_SELL;
   const double price = (type == OP_BUY) ? MarketInfo(sym, MODE_ASK)
                                         : MarketInfo(sym, MODE_BID);
   if(price <= 0.0)
     {
      PrintFormat("ORDER %I64d rejected: no %s price", cmd_id, side);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, 0, 0.0);
      return;
     }

   const int ticket = OrderSend(sym, type, norm, price, slip, 0, 0,
                                comment, magic, 0, clrWhite);
   g_req_px = price; // L1: requested/accepted price for the latency report
   g_send_ms = GetTickCount(); // L1: submit time (start of the broker call)
   if(ticket <= 0)
     {
      const int err = GetLastError();
      PrintFormat("ORDER %I64d REJECTED %s %.2f err=%d",
                  cmd_id, side, norm, err);
      SendReport(cmd_id, "REJECTED", 0.0, price, 0, 0.0);
      return;
     }

   double fillLots = norm;
   double fillPrice = price;
   if(OrderSelect(ticket, SELECT_BY_TICKET, MODE_TRADES))
     {
      fillLots  = OrderLots();
      fillPrice = OrderOpenPrice();
     }
   else
      PrintFormat("ORDER %I64d: ticket %I64d not selectable after open",
                  cmd_id, (long)ticket);
   PrintFormat("ORDER %I64d FILLED %s %.2f @ %.8f ticket=%I64d",
               cmd_id, side, fillLots, fillPrice, (long)ticket);
   SendReport(cmd_id, "FILLED", fillLots, fillPrice, (long)ticket, fillLots);
  }

//-------------------------------------------------------------------
// Close by position ticket: on MT4 this closes/reduces the net order.
// The remaining volume is re-read from the terminal before reporting.
//-------------------------------------------------------------------
void HandleClose(const long cmd_id, const string sym, const double lots,
                 const long position_ticket, const int slip,
                 const int magic, const string comment)
  {
   const long actual_ticket = AliasResolve(position_ticket);
   if(!OrderSelect((int)actual_ticket, SELECT_BY_TICKET, MODE_TRADES))
     {
      AliasClear(position_ticket);
      PrintFormat("ORDER %I64d: position %I64d (broker %I64d) not found",
                  cmd_id, position_ticket, actual_ticket);
      // -0.02 parses to -2 micro-lots: the "ticket no longer exists"
      // sentinel. The engine removes it from open_pos instead of retrying
      // close for a netted-off ticket.
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, -0.02);
      return;
     }
   if(OrderSymbol() != sym)
     {
      PrintFormat("ORDER %I64d: position symbol %s != %s",
                  cmd_id, OrderSymbol(), sym);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
      return;
     }
   const int type = OrderType();
   if(type > OP_SELL)
     {
      PrintFormat("ORDER %I64d: position %I64d is not market type %d",
                  cmd_id, actual_ticket, type);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
      return;
     }

   const double before = OrderLots();
   if(lots <= 0.0 || lots > before + 0.000001)
     {
      PrintFormat("ORDER %I64d: close %.2f exceeds position %I64d %.2f",
                  cmd_id, lots, actual_ticket, before);
      SendReport(cmd_id, "REJECTED", 0.0,
                 ClosePriceFor(type, sym), position_ticket, before);
      return;
     }
   const double minLot = MarketInfo(sym, MODE_MINLOT);
   if(lots < before - 0.000001 && lots < minLot - 0.000001)
     {
      PrintFormat("ORDER %I64d: partial %.2f below min %.2f",
                  cmd_id, lots, minLot);
      SendReport(cmd_id, "REJECTED", 0.0,
                 ClosePriceFor(type, sym), position_ticket, before);
      return;
     }
   if(!IsTradeAllowed())
     {
      PrintFormat("ORDER %I64d rejected: trading context busy/disabled",
                  cmd_id);
      SendReport(cmd_id, "REJECTED", 0.0, ClosePriceFor(type, sym),
                 position_ticket, before);
      return;
     }

   const double reqPrice = ClosePriceFor(type, sym);
   if(reqPrice <= 0.0)
     {
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, before);
      return;
     }
   // Snapshot open market tickets before the close. A partial close on an
   // MT4 hedging account closes the original ticket and opens a NEW ticket
   // for the remainder; the set difference identifies it even when several
   // 0.01 positions share the same magic/comment.
   long before_tickets[128];
   ArrayInitialize(before_tickets, 0);
   int  before_count = 0;
   for(int i = 0; i < OrdersTotal() && before_count < 128; i++)
     {
      if(!OrderSelect(i, SELECT_BY_POS, MODE_TRADES)) continue;
      if(OrderSymbol() != sym || OrderType() > OP_SELL) continue;
      before_tickets[before_count++] = (long)OrderTicket();
     }

   g_req_px = reqPrice; // L1: requested close price for the latency report
   g_send_ms = GetTickCount(); // L1: submit time (start of the broker call)
   if(!OrderClose((int)actual_ticket, lots, reqPrice, slip, clrWhite))
     {
      const int err = GetLastError();
      // MT4 can keep a netted-off ticket visible in MODE_TRADES until the
      // terminal refreshes; OrderClose then fails with ERR_INVALID_TICKET
      // (4108). That is "ticket gone", not "broker kept the position", and
      // the engine must not resend close for it.
      const bool ticket_gone =
         (err == 4108) ||
         !OrderSelect((int)actual_ticket, SELECT_BY_TICKET, MODE_TRADES);
      AliasClear(position_ticket);
      double remain = ticket_gone ? -0.02 : OrderLots();
      PrintFormat("ORDER %I64d CLOSE %I64d (broker %I64d) %.2f FAILED err=%d%s",
                  cmd_id, position_ticket, actual_ticket, lots, err,
                  ticket_gone ? " (ticket gone)" : "");
      SendReport(cmd_id, "REJECTED", 0.0, reqPrice,
                 position_ticket, remain);
      return;
     }

   double remain = 0.0;
   double fillPrice = reqPrice;
   long remain_ticket = actual_ticket;
   const bool stillOpen =
      OrderSelect((int)actual_ticket, SELECT_BY_TICKET, MODE_TRADES);
   if(!stillOpen && SelectHistory((int)actual_ticket))
     {
      if(OrderClosePrice() > 0.0)
         fillPrice = OrderClosePrice();
     }

   // Tickets that appeared during OrderClose. A hedging partial close
   // produces exactly one remainder ticket.
   long new_ticket = 0;
   double new_lots = 0.0;
   int new_count = 0;
   for(int i = 0; i < OrdersTotal(); i++)
     {
      if(!OrderSelect(i, SELECT_BY_POS, MODE_TRADES)) continue;
      if(OrderSymbol() != sym || OrderType() > OP_SELL) continue;
      const long t = (long)OrderTicket();
      bool existed = false;
      for(int j = 0; j < before_count; j++)
         if(before_tickets[j] == t)
           {
            existed = true;
            break;
           }
      if(existed) continue;
      new_ticket = t;
      new_lots = OrderLots();
      new_count++;
     }

   if(new_count == 1 && new_lots < before - 0.000001)
     {
      // Partial close moved the remainder to a new broker ticket.
      remain_ticket = new_ticket;
      remain = new_lots;
     }
   else if(stillOpen)
     {
      remain_ticket = actual_ticket;
      remain = OrderLots();
     }
   else
      remain = 0.0;

   if(remain < 0.000001)
      remain = 0.0;
   double closed = before - remain;
   if(closed <= 0.000001)
     {
      // OrderClose() returned true but the terminal still shows the old
      // volume. Some MT4 servers update the ticket asynchronously; trusting
      // the immediate re-read here caused a false REJECTED, after which the
      // engine resent close for a ticket that was already netted off.
      closed = lots;
      remain = before - lots;
      if(remain < 0.000001)
         remain = 0.0;
      PrintFormat("ORDER %I64d CLOSE %I64d accepted; stale volume %.2f, "
                  "reporting closed=%.2f left=%.2f",
                  cmd_id, position_ticket, before, closed, remain);
     }

   if(remain > 0.000001)
      AliasSet(position_ticket, remain_ticket);
   else
      AliasClear(position_ticket);

   PrintFormat("ORDER %I64d FILLED close %.2f @ %.8f ticket=%I64d "
               "broker=%I64d left=%.2f",
               cmd_id, closed, fillPrice, position_ticket, remain_ticket,
               remain);
   SendReport(cmd_id, "FILLED", closed, fillPrice, position_ticket, remain);
  }

//-------------------------------------------------------------------
bool ResolvePendingType(const string type_s, const string side, int &type)
  {
   const bool buy = (side == "BUY");
   if(type_s == "LIMIT" || type_s == "POSTONLY")
     {
      type = buy ? OP_BUYLIMIT : OP_SELLLIMIT;
      return(true);
     }
   if(type_s == "STOP")
     {
      type = buy ? OP_BUYSTOP : OP_SELLSTOP;
      return(true);
     }
   return(false);
  }

void HandlePending(const long cmd_id, const string side, const string sym,
                    const double lots, const string type_s,
                    const double raw_price, const int ttl_ms,
                    const int magic, const string comment)
  {
   const double minLot = MarketInfo(sym, MODE_MINLOT);
   const double maxLot = MarketInfo(sym, MODE_MAXLOT);
   const double stepLot = MarketInfo(sym, MODE_LOTSTEP);
   const int    digs = PriceDigits(sym);
   const double ask = MarketInfo(sym, MODE_ASK);
   const double bid = MarketInfo(sym, MODE_BID);
   double lotsNorm = NormalizeDouble(lots, 2);
   if(lotsNorm < minLot || lotsNorm > maxLot || stepLot <= 0.0 ||
      MathAbs(MathFloor(lotsNorm / stepLot + 0.5) * stepLot -
              lotsNorm) > 0.000001)
     {
      PrintFormat("ORDER %I64d: pending lots %.3f off grid", cmd_id, lots);
      SendReport(cmd_id, "REJECTED", 0.0, raw_price, 0, 0.0);
      return;
     }
   const double price = NormalizeDouble(raw_price, digs);
   if(price <= 0.0)
     {
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, 0, 0.0);
      return;
     }
   int type = -1;
   if(!ResolvePendingType(type_s, side, type))
     {
      SendReport(cmd_id, "REJECTED", 0.0, price, 0, 0.0);
      return;
     }

   bool invalid = false;
   if(type == OP_BUYLIMIT)
      invalid = (price >= ask);            // immediate or wrong side
   else if(type == OP_SELLLIMIT)
      invalid = (price <= bid);
   else if(type == OP_BUYSTOP)
      invalid = (price <= ask);
   else if(type == OP_SELLSTOP)
      invalid = (price >= bid);
   if(type_s == "POSTONLY")
     {
      // A post-only buy above the ask / sell below the bid would cross.
      invalid = (side == "BUY") ? (price >= ask) : (price <= bid);
     }
   if(invalid)
     {
      PrintFormat("ORDER %I64d: %s %s price %.8f invalid (bid %.8f ask %.8f)",
                  cmd_id, side, type_s, price, bid, ask);
      SendReport(cmd_id, "REJECTED", 0.0, price, 0, 0.0);
      return;
     }

   if(!IsTradeAllowed())
     {
      PrintFormat("ORDER %I64d rejected: trading context busy/disabled",
                  cmd_id);
      SendReport(cmd_id, "REJECTED", 0.0, price, 0, 0.0);
      return;
     }

   const int slot = TrackFreeSlot();
   if(slot < 0)
     {
      PrintFormat("ORDER %I64d rejected: pending tracking full", cmd_id);
      SendReport(cmd_id, "REJECTED", 0.0, price, 0, 0.0);
      return;
     }

   datetime expiration = 0;
   if(ttl_ms > 0)
     {
      const long ttl_sec = ((long)ttl_ms + 999) / 1000;
      expiration = TimeCurrent() + (datetime)(ttl_sec > 86400 ? 86400 : ttl_sec);
     }

   const int ticket = OrderSend(sym, type, lotsNorm, price, 0,
                               0, 0, comment, magic, expiration, clrWhite);
   if(ticket <= 0)
     {
      const int err = GetLastError();
      PrintFormat("ORDER %I64d REJECTED pending %s %.2f @ %.8f err=%d",
                  cmd_id, type_s, lotsNorm, price, err);
      SendReport(cmd_id, "REJECTED", 0.0, price, 0, 0.0);
      return;
     }

   TrackBind(slot, cmd_id, (long)ticket);
   double shownLots = lotsNorm;
   double shownPrice = price;
   if(OrderSelect(ticket, SELECT_BY_TICKET, MODE_TRADES))
     {
      shownLots  = OrderLots();
      shownPrice = OrderOpenPrice();
     }
   PrintFormat("ORDER %I64d NEW pending %s %.2f @ %.8f ticket=%I64d",
               cmd_id, type_s, shownLots, shownPrice, (long)ticket);
   SendReport(cmd_id, "NEW", shownLots, shownPrice, (long)ticket, shownLots);
  }

//-------------------------------------------------------------------
void HandleOrder(const int fields)
  {
   const long cmd_id = (long)StringToInteger(g_parts[1]);
   const string side = g_parts[2];
   const string sym  = g_parts[3];
   const double lots = StringToDouble(g_parts[4]);
   const long position_ticket = (long)StringToInteger(g_parts[5]);

   if(cmd_id <= 0)
     {
      Print("ORDER rejected: non-positive command id");
      return;
     }
   if(side != "BUY" && side != "SELL")
     {
      PrintFormat("ORDER %I64d rejected: bad side '%s'", cmd_id, side);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, 0, 0.0);
      return;
     }
   if(sym != g_trade_symbol)
     {
      PrintFormat("ORDER %I64d rejected: symbol '%s' != '%s'",
                  cmd_id, sym, g_trade_symbol);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, 0, 0.0);
      return;
     }
   if(lots <= 0.0)
     {
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, 0, 0.0);
      return;
     }

   long   policy_magic = 0;
   string policy_comment = "";
   string policy_fill = "auto";
   long   policy_dev = 0;
   long   policy_ttl = 0;

   if(fields > 6 && g_parts[6] == "POLICY")
     {
      if(fields < 12)
        {
         PrintFormat("ORDER %I64d: truncated POLICY", cmd_id);
         SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
         return;
        }
      policy_magic   = (long)StringToInteger(g_parts[7]);
      policy_comment = g_parts[8];
      if(policy_comment == "-") policy_comment = "";
      policy_fill    = g_parts[9];
      policy_dev     = (long)StringToInteger(g_parts[10]);
      policy_ttl     = (long)StringToInteger(g_parts[11]);
      if(StringLen(policy_comment) > 31 || policy_dev < 0 ||
         policy_dev > 10000 || policy_ttl < 0 || policy_ttl > 86400000)
        {
         PrintFormat("ORDER %I64d: invalid POLICY", cmd_id);
         SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
         return;
        }
     }

   // MT4 exposes no broker fill-mode selection. Auto is the only honest
   // policy; explicit FOK/IOC/RETURN would otherwise claim a control we lack.
   if(policy_fill != "auto" && policy_fill != "")
     {
      PrintFormat("ORDER %I64d rejected: MT4 cannot select fill '%s'",
                  cmd_id, policy_fill);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
      return;
     }
   if(policy_magic < 0 || policy_magic > 2147483647)
     {
      PrintFormat("ORDER %I64d rejected: magic outside MT4 int", cmd_id);
      SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
      return;
     }

   string type_s = "MARKET";
   double pending_price = 0.0;
   const bool policy = (fields > 6 && g_parts[6] == "POLICY");
   if(policy)
     {
      if(fields == 12)
         ;
      else if(fields == 14)
        {
         type_s = g_parts[12];
         pending_price = StringToDouble(g_parts[13]);
        }
      else
        {
         PrintFormat("ORDER %I64d: bad field count %d", cmd_id, fields);
         SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
         return;
        }
     }
   else
     {
      if(fields == 6)
         ;
      else if(fields == 8)
        {
         type_s = g_parts[6];
         pending_price = StringToDouble(g_parts[7]);
        }
      else
        {
         PrintFormat("ORDER %I64d: bad field count %d", cmd_id, fields);
         SendReport(cmd_id, "REJECTED", 0.0, 0.0, position_ticket, 0.0);
         return;
        }
     }
   if(type_s != "MARKET" && type_s != "LIMIT" && type_s != "STOP" &&
      type_s != "POSTONLY")
     {
      PrintFormat("ORDER %I64d: unknown type '%s'", cmd_id, type_s);
      SendReport(cmd_id, "REJECTED", 0.0, pending_price,
                 position_ticket, 0.0);
      return;
     }

   const int slip = (int)MathMin((double)policy_dev,
                                 (double)10000.0);
   const int magic = (int)policy_magic;

   if(position_ticket > 0)
     {
      HandleClose(cmd_id, sym, lots, position_ticket,
                  policy_dev > 0 ? slip : InpMaxSlippage,
                  magic, policy_comment);
      return;
     }
   if(type_s == "MARKET")
     {
      HandleOpen(cmd_id, side, sym, lots,
                 policy_dev > 0 ? slip : InpMaxSlippage,
                 policy_comment, magic);
      return;
     }
   HandlePending(cmd_id, side, sym, lots, type_s, pending_price,
                 (int)policy_ttl, magic, policy_comment);
  }

//-------------------------------------------------------------------
void PollPending()
  {
   for(int i = 0; i < TRACK_CAP; i++)
     {
      if(!g_active[i])
         continue;
      const long ticket = g_ticket[i];
      const long cmd_id = g_cmd_id[i];

      if(OrderSelect((int)ticket, SELECT_BY_TICKET, MODE_TRADES))
        {
         if(OrderType() <= OP_SELL)
           {
            SendReport(cmd_id, "FILLED", OrderLots(), OrderOpenPrice(),
                       ticket, OrderLots());
            TrackFree(i);
            continue;
           }
         // MT4 can keep an expired pending order visible in MODE_TRADES;
         // OrderExpiration() is the only reliable signal. Delete it and
         // report the terminal-side expiry instead of waiting forever.
         const datetime expiry = OrderExpiration();
         if(expiry > 0 && TimeCurrent() >= expiry)
           {
            const uint now_ms = GetTickCount();
            if(g_expiry_try_ms[i] == 0 ||
               now_ms - g_expiry_try_ms[i] >= 1000)
              {
               g_expiry_try_ms[i] = now_ms;
               const int pending_type = OrderType();
               const double close_px = ClosePriceFor(pending_type,
                                                     g_trade_symbol);
               if(OrderDelete((int)ticket))
                 {
                  PrintFormat("ORDER %I64d expired ticket %I64d (exp %s)",
                              cmd_id, ticket,
                              TimeToString(expiry, TIME_DATE|TIME_MINUTES));
                  SendReport(cmd_id, "CANCELLED", 0.0, close_px, ticket, 0.0);
                  TrackFree(i);
                 }
               else
                  PrintFormat("ORDER %I64d expired ticket %I64d delete err=%d",
                              cmd_id, ticket, GetLastError());
              }
           }
         continue;
        }

      if(SelectHistory(ticket))
        {
         if(OrderType() <= OP_SELL)
            SendReport(cmd_id, "FILLED", OrderLots(), OrderOpenPrice(),
                       ticket, 0.0);
         else
            SendReport(cmd_id, "CANCELLED", 0.0, OrderClosePrice(),
                       ticket, 0.0);
         TrackFree(i);
         continue;
        }

      const uint age_ms = GetTickCount() - g_sent_ms[i];
      if(age_ms > 30000)
        {
         PrintFormat("CANCEL watchdog: ORDER %I64d ticket %I64d not found",
                     cmd_id, ticket);
         SendReport(cmd_id, "REJECTED", 0.0, 0.0, ticket, 0.0);
         TrackFree(i);
        }
     }
  }

//-------------------------------------------------------------------
void HandleCommand(const string line)
  {
   const uint tRecv0 = GetTickCount(); // L1: ORDER/CLOSE received by the EA
   g_recv_ms = tRecv0;
   g_req_px  = 0.0;
   const int n = SplitFields(line);
   if(n < 1)
      return;
   const string verb = g_parts[0];

   if(verb == "AUDIT" && n >= 2)
     {
      SendAudit(g_parts[1]);
      return;
     }
   if(verb == "SPEC" && n >= 2)
     {
      SendSymbolSpec(g_parts[1]);
      return;
     }
   if(verb == "CANCEL" && n >= 2)
     {
      HandleCancel((long)StringToInteger(g_parts[1]));
      return;
     }
   if(verb == "LIST" && n >= 2)
     {
      if(g_parts[1] == "SYMBOLS")
         SendSymbolList();
      return;
     }
   if(verb == "PROTECT" && n >= 4)
     {
      HandleProtect((long)StringToInteger(g_parts[1]),
                    StringToDouble(g_parts[2]),
                    StringToDouble(g_parts[3]));
      return;
     }
   if(verb == "ORDER" && n >= 6)
     {
      HandleOrder(n);
      return;
     }

   const datetime now = TimeLocal();
   if(g_last_unknown == 0 || now - g_last_unknown >= 10)
     {
      PrintFormat("MqlTradeExecutor: unknown line from engine '%s'", line);
      g_last_unknown = now;
     }
  }

//-------------------------------------------------------------------
void OnTimer()
  {
   EnsureConnected();
   if(g_socket < 0)
      return;
   ProcessSocket();
   if(g_socket < 0)
      return;
   g_poll_ticks++;
   if(g_poll_ticks >= 5)
     {
      g_poll_ticks = 0;
      PollPending();
     }
  }

void OnTick()
  {
   if(g_socket < 0)
      EnsureConnected();
   if(g_socket >= 0)
      ProcessSocket();
  }

void OnTrade()
  {
   if(g_socket >= 0)
      PollPending();
  }

//-------------------------------------------------------------------
int OnInit()
  {
   if(!MQLInfoInteger(MQL_DLLS_ALLOWED))
     {
      Print("MqlTradeExecutor: DLL imports are disabled. Enable Tools -> "
            "Options -> Expert Advisors -> Allow DLL imports.");
      return(INIT_FAILED);
     }
   if(InpPort <= 0 || InpPort > 65535)
     {
      PrintFormat("MqlTradeExecutor: invalid InpPort %d", InpPort);
      return(INIT_PARAMETERS_INCORRECT);
     }
   if(InpHost == "")
     {
      Print("MqlTradeExecutor: InpHost is empty");
      return(INIT_PARAMETERS_INCORRECT);
     }
   if(InpMaxSlippage < 0 || InpMaxSlippage > 10000)
     {
      PrintFormat("MqlTradeExecutor: invalid InpMaxSlippage %d",
                  InpMaxSlippage);
      return(INIT_PARAMETERS_INCORRECT);
     }
   if(InpAuthToken != "" &&
      (StringFind(InpAuthToken, "|", 0) >= 0 ||
       StringFind(InpAuthToken, "\r", 0) >= 0 ||
       StringFind(InpAuthToken, "\n", 0) >= 0))
     {
      Print("MqlTradeExecutor: InpAuthToken contains a wire separator");
      return(INIT_PARAMETERS_INCORRECT);
     }

   g_trade_symbol = (InpSymbolOverride != "" ? InpSymbolOverride : _Symbol);
   if(!IsTradableSymbol(g_trade_symbol))
     {
      PrintFormat("MqlTradeExecutor: '%s' is not in MarketInfo; "
                  "select it in Market Watch first", g_trade_symbol);
      return(INIT_PARAMETERS_INCORRECT);
     }
   if(!WsaInit())
     {
      PrintFormat("MqlTradeExecutor: WSAStartup failed err=%d",
                  WSAGetLastError());
      return(INIT_FAILED);
     }

   EventSetMillisecondTimer(10);
   PrintFormat("MqlTradeExecutor: symbol=%s -> %s:%d (DLL imports on)",
               g_trade_symbol, InpHost, InpPort);
   return(INIT_SUCCEEDED);
  }

void OnDeinit(const int reason)
  {
   EventKillTimer();
   Disconnect();
   if(g_wsa_ready)
      WSACleanup();
   g_wsa_ready = false;
  }
//+------------------------------------------------------------------+
