//+------------------------------------------------------------------+
//|                                             MqlTradeExecutor.mq5 |
//|  HFT Platform — MT5 executor EA (engine → EA order leg)          |
//|                                                                  |
//|  Connects as a TCP CLIENT to the platform's EaOrderVenue         |
//|  (order_venue "ea", ea_port default 127.0.0.1:21003). The engine |
//|  sends one command per line ('|' separator):                      |
//|                                                                  |
//|  ORDER|<id>|BUY|SYMBOL|lots|pos               → market order   |
//|    ORDER|7|BUY|EURUSD|0.01|0                        → market buy  |
//|    ORDER|8|SELL|EURUSD|0.01|123456                  → close pos   |
//|                                                                  |
//|  PROTECT|<ticket>|<sl_price>|<tp_price>          broker bracket  |
//|    PROTECT|123456|1.08350|1.08600      → set SL/TP on that ticket  |
//|                                          (0 = leave that side)   |
//|                                                                  |
//|  And the EA answers, one line per deal:                          |
//|                                                                  |
//|    REPORT|<id>|status|lots|price|pos|pos_volume                  |
//|    REPORT|7|FILLED|0.01|1.08456|987654321|0.01                  |
//|                                                                  |
//|  Execution: OrderSendAsync + OnTradeTransaction (same fast path  |
//|  as FH_RegPipe v4.10: async, sub-ms handler, µs telemetry).      |
//|  Volume: command lots are in LOTS (engine sends exact decimals); |
//|  fill reports carry the deal volume actually executed.           |
//|                                                                  |
//|  Setup: attach to a chart of the symbol to trade, allow          |
//|  "Algorithmic trading", keep hft_mvp running with                |
//|  order_venue "ea" (ea_port must match InpPort).                  |
//+------------------------------------------------------------------+
// S12 broker contract spec: the engine asks SPEC|<symbol> after attach and
// the EA answers SPEC|<symbol>|<digits>|<point>|<min_lots>|<max_lots>|
// <lot_step>|<stops_points>|<freeze_points>|<fok,ioc,return,boc|->. On an
// unknown symbol it answers SPECERR|<symbol>|<reason> instead. The engine
// validates order lots and the S11 fill mode against this real terminal
// spec; the values in config are only a fallback until the EA replies.
#property copyright "HFT Platform MVP"
#property version   "1.00"
#property strict

#include <Trade\Trade.mqh>

input string InpHost           = "127.0.0.1"; // Platform host (EaOrderVenue)
input int    InpPort           = 21003;       // EaOrderVenue port (ea_port)
input int    InpReconnectSec   = 5;           // Reconnect delay, seconds
input ulong  InpMaxSlippage    = 10;          // Deviation, points
input string InpSymbolOverride = "";          // Trade this instead of chart symbol ("" = chart)
input string InpAuthToken      = "";          // Shared token sent as AUTH|token ("" = off)

int      g_socket       = INVALID_HANDLE;
datetime g_last_attempt = 0;
string   g_trade_symbol = "";

CTrade            g_trade;
MqlTradeRequest   g_req_tpl;
uchar             g_rx[];

// pending command tracking: command id → order ticket (FH_RegPipe pattern)
#define TRACK_CAP 64
ulong  g_cmdId[TRACK_CAP];
 ulong  g_ticket[TRACK_CAP];
 ulong  g_tSent[TRACK_CAP];
 ulong  g_tRecv[TRACK_CAP];      // ORDER line received by the EA (us)
 ulong  g_tAccept[TRACK_CAP];    // OrderSendAsync accepted / order in market
 double g_reqPx[TRACK_CAP];      // price the EA requested (accepted market)
 int    g_side[TRACK_CAP];       // 1 = in use, 0 = free

ulong  g_nextUnknownWarn = 0;

int OnInit()
  {
   g_trade_symbol = (InpSymbolOverride != "" ? InpSymbolOverride : _Symbol);

   ZeroMemory(g_req_tpl);
   g_req_tpl.action    = TRADE_ACTION_DEAL;
   g_req_tpl.symbol    = g_trade_symbol;
   g_req_tpl.deviation = InpMaxSlippage;
   g_req_tpl.magic     = 0;     // manual-look: no magic, no comment
   g_req_tpl.comment   = "";

   long filling = SymbolInfoInteger(g_trade_symbol, SYMBOL_FILLING_MODE);
   if((filling & SYMBOL_FILLING_FOK) == SYMBOL_FILLING_FOK)
      g_req_tpl.type_filling = ORDER_FILLING_FOK;
   else if((filling & SYMBOL_FILLING_IOC) == SYMBOL_FILLING_IOC)
      g_req_tpl.type_filling = ORDER_FILLING_IOC;
   else
      g_req_tpl.type_filling = ORDER_FILLING_RETURN;

   EventSetMillisecondTimer(5);   // 5 ms command drain (FH_RegPipe cadence)
   PrintFormat("EA executor: symbol=%s → %s:%d", g_trade_symbol, InpHost, InpPort);
   return INIT_SUCCEEDED;
  }

void OnDeinit(const int reason)
  {
   EventKillTimer();
   if(g_socket != INVALID_HANDLE)
     {
      SocketClose(g_socket);
      g_socket = INVALID_HANDLE;
     }
  }

void OnTimer() { ProcessSocket(); PushAudit(); }
void OnTick()  { ProcessSocket(); }

//-------------------------------------------------------------------
// AUDIT push (ground truth): every ~5s tell the engine how many positions
// THIS terminal actually holds for the trade symbol and the net volume.
// Engine books say flat? Terminal says otherwise? This line settles it.
//-------------------------------------------------------------------
int g_auditTick = 0;
int g_auditLastCount = -1;

void PushAudit()
  {
   if(g_socket == INVALID_HANDLE) return;
   if(++g_auditTick < 400) return;    // 5 ms timer -> ~every 2 s
   g_auditTick = 0;
   SendAudit(g_trade_symbol);
  }

// AUDIT|<symbol> request -> POS lines + AUDITEND (ticket ground truth)
void SendAudit(string sym)
  {
   if(g_socket == INVALID_HANDLE) return;
   int    count = 0;
   double net   = 0.0;
   string frame = "";
   for(int i = PositionsTotal() - 1; i >= 0; i--)
     {
      ulong ticket = (ulong)PositionGetTicket(i);
      if(ticket == 0) continue;
      if(PositionGetString(POSITION_SYMBOL) != sym) continue;
      long   type = PositionGetInteger(POSITION_TYPE);
      double vol  = PositionGetDouble(POSITION_VOLUME);
      double px   = PositionGetDouble(POSITION_PRICE_OPEN);
      count++;
      net += (type == POSITION_TYPE_BUY) ? vol : -vol;
      frame += StringFormat("POS|%I64u|%d|%.2f|%.5f|%s", ticket, (int)type, vol, px, sym) + CharToString(10);
     }
   frame += StringFormat("AUDITEND|%s|%d|%.2f", sym, count, net) + CharToString(10);
   uchar bytes[];
   int len = StringToCharArray(frame, bytes, 0, WHOLE_ARRAY, CP_UTF8);
   if(len > 0 && bytes[len - 1] == 0) len--;
   SocketSend(g_socket, bytes, len);
   g_auditLastCount = count;
  }

void SendFrame(string frame)
  {
   if(g_socket == INVALID_HANDLE) return;
   uchar bytes[];
   int len = StringToCharArray(frame, bytes, 0, WHOLE_ARRAY, CP_UTF8);
   if(len > 0 && bytes[len - 1] == 0) len--;
   if(len > 0) SocketSend(g_socket, bytes, len);
  }

//-------------------------------------------------------------------
// S12 broker contract spec: the engine validates/derives order lots and
// S11 fill modes against the terminal's real symbol instead of a copied
// config. Sent on request only (engine asks after each EA attach).
//   SPEC|symbol|digits|point|min_lots|max_lots|lot_step|stops|freeze|fills
//-------------------------------------------------------------------
void SendSymbolSpec(string sym)
  {
   if(!SymbolSelect(sym, true))
     {
      SendFrame("SPECERR|" + sym + "|symbol not found" + CharToString(10));
      return;
     }
   long   digits = SymbolInfoInteger(sym, SYMBOL_DIGITS);
   double point  = SymbolInfoDouble(sym, SYMBOL_POINT);
   double vmin   = SymbolInfoDouble(sym, SYMBOL_VOLUME_MIN);
   double vmax   = SymbolInfoDouble(sym, SYMBOL_VOLUME_MAX);
   double vstep  = SymbolInfoDouble(sym, SYMBOL_VOLUME_STEP);
   long   stops  = SymbolInfoInteger(sym, SYMBOL_TRADE_STOPS_LEVEL);
   long   freez  = SymbolInfoInteger(sym, SYMBOL_TRADE_FREEZE_LEVEL);
   long   fill   = SymbolInfoInteger(sym, SYMBOL_FILLING_MODE);

   string modes = "";
   if((fill & SYMBOL_FILLING_FOK) == SYMBOL_FILLING_FOK)    modes += "fok,";
   if((fill & SYMBOL_FILLING_IOC) == SYMBOL_FILLING_IOC)    modes += "ioc,";
   // MQL5 has no SYMBOL_FILLING_RETURN flag: FOK/IOC/BOC are market-execution
   // flags, while ORDER_FILLING_RETURN is implicit for pending orders. Advertise
   // "return" only when the symbol exposes no market fill flags at all, which is
   // the pending-only case this EA handles with ORDER_FILLING_RETURN.
   if((fill & (SYMBOL_FILLING_FOK | SYMBOL_FILLING_IOC)) == 0)
      modes += "return,";
   if((fill & SYMBOL_FILLING_BOC) == SYMBOL_FILLING_BOC)    modes += "boc,";
   if(modes == "") modes = "-";
   else modes = StringSubstr(modes, 0, StringLen(modes) - 1);

   string frame = StringFormat(
      "SPEC|%s|%d|%s|%.2f|%.2f|%.2f|%d|%d|%s",
      sym, (int)digits, DoubleToString(point, 8), vmin, vmax, vstep,
      (int)stops, (int)freez, modes) + CharToString(10);
   SendFrame(frame);
   PrintFormat("EA executor: SPEC %s digits=%d point=%s lots=%s/%s/%s "
               "stops=%d freeze=%d fills=%s",
               sym, (int)digits, DoubleToString(point, 8),
               DoubleToString(vmin, 2), DoubleToString(vmax, 2),
               DoubleToString(vstep, 2), (int)stops, (int)freez, modes);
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
      frame += "SYMBOL|" + name + CharToString(10);
      sent++;
      // flush in batches so a large Market Watch does not build one buffer
      if(sent % 128 == 0)
        {
         SendFrame(frame);
         frame = "";
        }
     }
   frame += "SYMBOLEND|" + IntegerToString(sent) + CharToString(10);
   SendFrame(frame);
   PrintFormat("EA executor: SYMBOL list sent %d/%d (cap %d)",
               sent, total, SYMBOL_LIST_CAP);
  }

void ProcessSocket()
  {
   // self-healing: a socket handle whose TCP peer is gone (engine restart)
   // must be closed or the EA never retries — same guard as the feeder
   if(g_socket != INVALID_HANDLE && !SocketIsConnected(g_socket))
     {
      PrintFormat("EA executor: connection lost — reconnecting");
      SocketClose(g_socket);
      g_socket = INVALID_HANDLE;
     }

   if(g_socket == INVALID_HANDLE)
     {
      datetime now = TimeLocal();
      if(now - g_last_attempt < InpReconnectSec) return;
      g_last_attempt = now;
      g_socket = SocketCreate();
      if(g_socket == INVALID_HANDLE) return;
      if(!SocketConnect(g_socket, InpHost, InpPort, 3000))
        {
         PrintFormat("EA executor: connect %s:%d failed (err %d) — retry %ds",
                     InpHost, InpPort, GetLastError(), InpReconnectSec);
         SocketClose(g_socket);
         g_socket = INVALID_HANDLE;
         return;
        }
      PrintFormat("EA executor: CONNECTED to %s:%d", InpHost, InpPort);
      if(InpAuthToken != "")
        {
         string hello = "AUTH|" + InpAuthToken + CharToString(10);
         uchar hb[];
         int hlen = StringToCharArray(hello, hb, 0, WHOLE_ARRAY, CP_UTF8);
         if(hlen > 0 && hb[hlen - 1] == 0) hlen--;
         SocketSend(g_socket, hb, hlen);
        }
      return;
     }

   //---------------------------------------------------------------
   // Drain command stream (may contain several frames per read).
   //---------------------------------------------------------------
   uint avail = SocketIsReadable(g_socket);
   if(avail == 0) return;

   uchar data[];
   uint read = SocketRead(g_socket, data, avail, 100);
   if(read == 0) return;

   int old = ArraySize(g_rx);
   ArrayResize(g_rx, old + (int)read);
   for(int i = 0; i < (int)read; i++) g_rx[old + i] = data[i];
   ProcessBuffer();
  }

void ProcessBuffer()
  {
   int size  = ArraySize(g_rx);
   int start = 0;
   while(true)
     {
      int nl = -1;
      for(int i = start; i < size; i++)
         if(g_rx[i] == '\n') { nl = i; break; }
      if(nl < 0) break;

      string line = "";
      for(int i = start; i < nl; i++)
         line += CharToString((uchar)g_rx[i]);
      StringReplace(line, "\r", "");
      start = nl + 1;

      if(StringLen(line) > 0)
         HandleCommand(line);
     }
   if(start > 0)
     {
      int rem = size - start;
      ArrayResize(g_rx, rem);
      for(int i = 0; i < rem; i++) g_rx[i] = g_rx[start + i];
     }
   if(ArraySize(g_rx) > 65536) ArrayResize(g_rx, 0); // runaway — drop
  }

//-------------------------------------------------------------------
// ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<pos>[|type|price]
//  - Market:   ORDER|id|BUY|EURUSD|0.01|0
//  - Pending:  ORDER|id|BUY|EURUSD|0.01|0|LIMIT|1.08500
//  - Cancel:   CANCEL|id
//-------------------------------------------------------------------
//-------------------------------------------------------------------
// Broker-side protective bracket (engine S8):
//   PROTECT|<position_ticket>|<sl_price>|<tp_price>
// Absolute prices, 0 = no level on that side. This is a safety bracket;
// the engine's own exit logic remains the fast path.
//-------------------------------------------------------------------
void HandleProtect(ulong ticket, double sl, double tp)
  {
   if(ticket == 0) return;
   if(!PositionSelectByTicket(ticket))
     {
      PrintFormat("PROTECT %I64u: position not found", ticket);
      SendFrame("PROTECTFAIL|" + IntegerToString(ticket) +
                "|4108|0|0\n");
      return;
     }
   // A repeated identical request must still answer, or the engine waits for
   // an outcome that never comes.
   if(sl > 0 && PositionGetDouble(POSITION_SL) == sl &&
      (tp <= 0 || PositionGetDouble(POSITION_TP) == tp))
     {
      SendFrame("PROTECTED|" + IntegerToString(ticket) + "|" +
                DoubleToString(PositionGetDouble(POSITION_SL), 8) + "|" +
                DoubleToString(PositionGetDouble(POSITION_TP), 8) + "\n");
      return;
     }
   MqlTradeRequest req = {};
   MqlTradeResult  res = {};
   const string sym  = PositionGetString(POSITION_SYMBOL);
   const int    digs = (int)SymbolInfoInteger(sym, SYMBOL_DIGITS);
   const long   type = PositionGetInteger(POSITION_TYPE);
   const long   stop = SymbolInfoInteger(sym, SYMBOL_TRADE_STOPS_LEVEL);
   const double pt   = SymbolInfoDouble(sym, SYMBOL_POINT);
   const double bid  = SymbolInfoDouble(sym, SYMBOL_BID);
   const double ask  = SymbolInfoDouble(sym, SYMBOL_ASK);
   req.action   = TRADE_ACTION_SLTP;
   req.symbol   = sym;
   req.position = ticket;
   req.sl       = sl > 0 ? NormalizeDouble(sl, digs) : 0;
   req.tp       = tp > 0 ? NormalizeDouble(tp, digs) : 0;
   if(stop > 0 && req.sl > 0)
     {
      // keep the bracket outside the broker minimum distance
      if(type == POSITION_TYPE_BUY && req.sl > bid - stop*pt)
         req.sl = NormalizeDouble(bid - stop*pt, digs);
      else if(type == POSITION_TYPE_SELL && req.sl < ask + stop*pt)
         req.sl = NormalizeDouble(ask + stop*pt, digs);
     }
   if(stop > 0 && req.tp > 0)
     {
      if(type == POSITION_TYPE_BUY && req.tp < ask + stop*pt)
         req.tp = NormalizeDouble(ask + stop*pt, digs);
      else if(type == POSITION_TYPE_SELL && req.tp > bid - stop*pt)
         req.tp = NormalizeDouble(bid - stop*pt, digs);
     }
   if(!OrderSend(req, res))
     {
      PrintFormat("PROTECT %I64u FAILED ret=%u err=%d",
                  ticket, res.retcode, GetLastError());
      SendFrame("PROTECTFAIL|" + IntegerToString(ticket) + "|" +
                IntegerToString((int)res.retcode) + "|" +
                DoubleToString(req.sl, 8) + "|" +
                DoubleToString(req.tp, 8) + "\n");
     }
   else
     {
      PrintFormat("PROTECT %I64u sl=%.8f tp=%.8f ret=%u",
                  ticket, req.sl, req.tp, res.retcode);
      SendFrame("PROTECTED|" + IntegerToString(ticket) + "|" +
                DoubleToString(req.sl, 8) + "|" +
                DoubleToString(req.tp, 8) + "\n");
     }
  }

void HandleCommand(string line)
  {
   const ulong tRecv0 = GetMicrosecondCount(); // EA-received timestamp (L1)
   string parts[];
   int n = StringSplit(line, '|', parts);
   if(n >= 2 && parts[0] == "AUDIT") { SendAudit(parts[1]); return; }
   if(n >= 2 && parts[0] == "SPEC")  { SendSymbolSpec(parts[1]); return; }
   if(n >= 2 && parts[0] == "CANCEL")
     { HandleCancel((ulong)StringToInteger(parts[1])); return; }
   if(n >= 2 && parts[0] == "LIST")
     {
      if(parts[1] == "SYMBOLS") SendSymbolList();
      return;
     }
   // PROTECT|<ticket>|<sl>|<tp> - the S8 broker bracket. This dispatch was
   // missing: HandleProtect existed but no incoming PROTECT line ever reached
   // it, so the engine never received PROTECTED/PROTECTFAIL and treated every
   // bracket as fire-and-forget.
   if(n >= 4 && parts[0] == "PROTECT")
     {
      HandleProtect((ulong)StringToInteger(parts[1]),
                    StringToDouble(parts[2]),
                    StringToDouble(parts[3]));
      return;
     }
   if(n < 6 || parts[0] != "ORDER")
     {
      ulong now = GetTickCount64();
      if(now > g_nextUnknownWarn)
        {
         PrintFormat("⚠️ unknown line from engine: '%s'", line);
         g_nextUnknownWarn = now + 10000;
        }
      return;
     }

   ulong cmdId     = (ulong)StringToInteger(parts[1]);
   string sideS    = parts[2];
   string lotStr   = parts[4];
   ulong posTicket = (ulong)StringToInteger(parts[5]);
   string typeS = "MARKET";
   string priceStr = "";

   // S11 policy suffix:
   // ORDER|id|side|symbol|lots|pos|POLICY|magic|comment|fill|dev|ttl[|type|price]
   ulong  policyMagic = 0;
   string policyComment = "";
   string policyFill = "auto";
   long   policyDev = 0;
   long   policyTtlMs = 0;
   int    typeIdx = 6;
   if(n > 6 && parts[6] == "POLICY")
     {
      if(n < 12)
        {
         PrintFormat("ORDER %I64u: truncated POLICY", cmdId);
         SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
         return;
        }
      policyMagic   = (ulong)StringToInteger(parts[7]);
      policyComment = parts[8];
      if(policyComment == "-") policyComment = "";
      policyFill    = parts[9];
      policyDev     = (long)StringToInteger(parts[10]);
      policyTtlMs   = (long)StringToInteger(parts[11]);
      typeIdx = 12;
      if(StringLen(policyComment) > 31 || policyDev < 0 ||
         policyDev > 10000 || policyTtlMs < 0 ||
         policyTtlMs > 86400000)
        {
         PrintFormat("ORDER %I64u: invalid POLICY", cmdId);
         SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
         return;
        }
     }

   // Legacy market (6 fields) / pending (8 fields); policy market is 12,
   // policy pending is 14. Anything else is malformed.
   if((typeIdx == 6 && n != 6 && n != 8) ||
      (typeIdx == 12 && n != 12 && n != 14))
     {
      PrintFormat("ORDER %I64u: bad field count %d", cmdId, n);
      SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
      return;
     }
   if(n > typeIdx)
     {
      typeS = parts[typeIdx];
      priceStr = parts[typeIdx + 1];
      if(typeS != "LIMIT" && typeS != "STOP" && typeS != "POSTONLY")
        {
         PrintFormat("ORDER %I64u: unknown type '%s'", cmdId, typeS);
         SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
         return;
        }
     }

   // Parse numeric values for trading operations
   double lots = StringToDouble(lotStr);
   double pendPrice = StringToDouble(priceStr);

   if(!TerminalInfoInteger(TERMINAL_TRADE_ALLOWED) ||
      !MQLInfoInteger(MQL_TRADE_ALLOWED))
    {
     PrintFormat("❌ ORDER %I64u: ALGO TRADING OFF — aktifkan tombol Algo Trading "
                 "di toolbar terminal + ceklis 'Allow Algo Trading' pada EA", cmdId);
     SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
     return;
    }

   double lotsNorm = NormalizeVolume(lots);
   if(lotsNorm <= 0)
    {
     PrintFormat("❌ ORDER %I64u: volume %.2f below min/step", cmdId, lots);
     SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
     return;
    }

   MqlTradeRequest req = g_req_tpl;
   MqlTradeResult  res = {};
   req.volume = lotsNorm;

   req.magic = policyMagic;
   if(policyComment != "") req.comment = policyComment;
   if(policyDev > 0) req.deviation = (ulong)policyDev;

   string fillLow = policyFill;
   StringToLower(fillLow);
   if(fillLow == "fok")         req.type_filling = ORDER_FILLING_FOK;
   else if(fillLow == "ioc")    req.type_filling = ORDER_FILLING_IOC;
   else if(fillLow == "return") req.type_filling = ORDER_FILLING_RETURN;
   else if(fillLow != "auto")
     {
      PrintFormat("ORDER %I64u: invalid fill '%s'", cmdId, policyFill);
      SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
      return;
     }
   if(typeS != "MARKET" && fillLow != "auto" && fillLow != "return")
     {
      PrintFormat("ORDER %I64u: pending orders require RETURN fill", cmdId);
      SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
      return;
     }

   bool sent = false;
   if(posTicket > 0)
     {
      //---------------------------------------------------------------
      // CLOSE-BY-POSITION (the ONLY reliable close on a HEDGING account):
      // an opposite-side order would OPEN a new position, not close. Any
      // command carrying a position ticket closes that exact position —
      // direction is derived from the position itself.
      //---------------------------------------------------------------
      if(!PositionSelectByTicket(posTicket))
        {
         PrintFormat("❌ ORDER %I64u: position %I64u not found", cmdId, posTicket);
         SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
         return;
        }
      long ptype  = PositionGetInteger(POSITION_TYPE);
      req.position = posTicket;
      req.type     = (ptype == POSITION_TYPE_BUY) ? ORDER_TYPE_SELL
                                                  : ORDER_TYPE_BUY;
      req.price    = (ptype == POSITION_TYPE_BUY)
                     ? SymbolInfoDouble(g_trade_symbol, SYMBOL_BID)
                     : SymbolInfoDouble(g_trade_symbol, SYMBOL_ASK);
      sent = OrderSendAsync(req, res);
     }
   else if(typeS != "MARKET")
     {
      // limit / stop / post-only pending order
      const bool isBuy = (sideS == "BUY");
      req.action = TRADE_ACTION_PENDING;
      req.price  = pendPrice;
      if(typeS == "LIMIT" || typeS == "POSTONLY")
         req.type = isBuy ? ORDER_TYPE_BUY_LIMIT : ORDER_TYPE_SELL_LIMIT;
      else if(typeS == "STOP")
         req.type = isBuy ? ORDER_TYPE_BUY_STOP : ORDER_TYPE_SELL_STOP;
      else
        {
         SendReport(cmdId, "REJECTED", 0.0, pendPrice, 0);
         return;
        }
      req.type_filling = ORDER_FILLING_RETURN;
      if(policyTtlMs > 0)
        {
         int ttlSec = (int)MathCeil(policyTtlMs / 1000.0);
         if(ttlSec < 1) ttlSec = 1;
         req.type_time  = ORDER_TIME_SPECIFIED;
         req.expiration = TimeCurrent() + ttlSec;
        }
      sent = OrderSendAsync(req, res);
     }
   else if(sideS == "BUY")
     {
      req.type  = ORDER_TYPE_BUY;
      req.price = SymbolInfoDouble(g_trade_symbol, SYMBOL_ASK);
      sent      = OrderSendAsync(req, res);
     }
   else if(sideS == "SELL")
     {
      req.type  = ORDER_TYPE_SELL;
      req.price = SymbolInfoDouble(g_trade_symbol, SYMBOL_BID);
      sent      = OrderSendAsync(req, res);
     }
   else
     {
      PrintFormat("❌ ORDER %I64u: unknown side '%s'", cmdId, sideS);
      SendReport(cmdId, "REJECTED", 0.0, 0.0, posTicket);
      return;
     }

   if(!sent)
     {
      PrintFormat("❌ ORDER %I64u: OrderSendAsync failed (err %d)",
                  cmdId, GetLastError());
      SendReport(cmdId, "REJECTED", 0.0,
                 SymbolInfoDouble(g_trade_symbol, SYMBOL_BID), posTicket);
      return;
     }

   TrackPushPending(cmdId, GetMicrosecondCount(), tRecv0, req.price);
   PrintFormat("⚡ ORDER %I64u %s %.2f sent (async)",
               cmdId, sideS, lotsNorm);
  }

//-------------------------------------------------------------------
// Track helpers (FH_RegPipe v4.10 pattern): OrderSendAsync returns the
// ticket via TRADE_TRANSACTION_ORDER_ADD, NOT in res.order — so sent
// commands wait in a FIFO; ORDER_ADD binds the real ticket, DEAL_ADD
// matches by it and reports.
//-------------------------------------------------------------------
ulong g_fifoCmd[TRACK_CAP];  // commands awaiting their ticket
ulong g_fifoTS[TRACK_CAP];
ulong g_fifoRecv[TRACK_CAP]; // EA receive time for each pending command
double g_fifoPx[TRACK_CAP];  // requested (accepted) price per pending command
int   g_fifoHead = 0, g_fifoTail = 0, g_fifoCount = 0;

void TrackPushPending(ulong cmdId, ulong tSent, ulong tRecv, double reqPx)
  {
   if(g_fifoCount >= TRACK_CAP)   // overwrite oldest
     { g_fifoHead = (g_fifoHead + 1) % TRACK_CAP; g_fifoCount--; }
   g_fifoCmd[g_fifoTail]  = cmdId;
   g_fifoTS[g_fifoTail]   = tSent;
   g_fifoRecv[g_fifoTail] = tRecv;
   g_fifoPx[g_fifoTail]   = reqPx;
   g_fifoTail = (g_fifoTail + 1) % TRACK_CAP;
   g_fifoCount++;
  }

bool TrackPopPending(ulong &cmdId, ulong &tSent, ulong &tRecv, double &reqPx)
  {
   if(g_fifoCount <= 0) return false;
   cmdId  = g_fifoCmd[g_fifoHead];
   tSent  = g_fifoTS[g_fifoHead];
   tRecv  = g_fifoRecv[g_fifoHead];
   reqPx  = g_fifoPx[g_fifoHead];
   g_fifoHead = (g_fifoHead + 1) % TRACK_CAP;
   g_fifoCount--;
   return true;
  }

void TrackBind(ulong cmdId, ulong ticket, ulong tSent, ulong tRecv,
               double reqPx)
  {
   int slot = -1;
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_side[i] == 0) { slot = i; break; }
   if(slot < 0) slot = 0;   // overwrite oldest
   g_cmdId[slot]  = cmdId;
   g_ticket[slot] = ticket;
   g_tSent[slot]  = tSent;
   g_tRecv[slot]  = tRecv;
   g_tAccept[slot]= 0;      // set when the order lands in the market
   g_reqPx[slot]  = reqPx;  // price the EA requested (accepted)
   g_side[slot]   = 1;
  }

int TrackFindByTicket(ulong ticket)
  {
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_side[i] != 0 && g_ticket[i] == ticket) return i;
   return -1;
  }

void TrackFree(int idx)
  {
   if(idx >= 0 && idx < TRACK_CAP) g_side[idx] = 0;
  }

//-------------------------------------------------------------------
// Report line back to the engine (AUTH token mode only)
// REPORT|id|status|lots|price|pos
//-------------------------------------------------------------------
void SendReport(ulong cmdId, string status, double lots, double price,
                ulong posTicket, ulong tRecv = 0, ulong tAccept = 0,
                ulong tDeal = 0, double accPx = 0.0)
  {
   if(g_socket == INVALID_HANDLE) return;
   // Base REPORT format: REPORT|id|status|lots|price|pos|pos_volume
   // pos_volume is the broker's REMAINING position volume after this deal
   // (0 = flat). The engine uses it as ground truth for close bookkeeping;
   // older engines simply ignore the trailing field.
   double posQty = 0.0;
   if(posTicket > 0 && PositionSelectByTicket(posTicket))
      posQty = PositionGetDouble(POSITION_VOLUME);
   // L1 blank-spot timing: append EA-relative DELTAS (ms) so the engine needs
   // no clock sync with the terminal:
   //   acc_dt = accept - recv  (EA receive -> order accepted in market)
   //   deal_dt = deal - recv   (EA receive -> deal/fill confirmed)
   // accepted->deal = deal_dt - acc_dt. Absent (0/0) when unknown (e.g. rejects,
   // or an older engine that ignores the trailing fields).
   long acc_dt  = 0;
   long deal_dt = 0;
   if(tRecv > 0)
     {
      // GetMicrosecondCount() is microseconds; REPORT fields are ms.
      if(tAccept > 0) acc_dt  = (long)((tAccept - tRecv) / 1000);
      if(tDeal   > 0) deal_dt = (long)((tDeal   - tRecv) / 1000);
     }
   string frame = StringFormat("REPORT|%I64u|%s|%.2f|%.8f|%I64u|%.2f|%I64d|%I64d|%.8f\n",
                               cmdId, status, lots, price, posTicket,
                               posQty, acc_dt, deal_dt, accPx);
   uchar bytes[];
   int len = StringToCharArray(frame, bytes, 0, WHOLE_ARRAY, CP_UTF8);
   if(len > 0 && bytes[len - 1] == 0) len--; // drop the NUL terminator
   SocketSend(g_socket, bytes, len);
   PrintFormat("→ %s", frame);
  }

//-------------------------------------------------------------------
// OnTradeTransaction: async fills → REPORT lines (FH_RegPipe pattern)
//-------------------------------------------------------------------
int TrackFindCmd(ulong cmdId)
  {
   for(int i = 0; i < TRACK_CAP; i++)
      if(g_side[i] == 1 && g_cmdId[i] == cmdId) return i;
   return -1;
  }

void HandleCancel(ulong cmdId)
  {
   int idx = TrackFindCmd(cmdId);
   if(idx < 0)
     {
      PrintFormat("CANCEL %I64u: no ticket bound", cmdId);
      return;
     }
   MqlTradeRequest req = {};
   MqlTradeResult  res = {};
   req.action = TRADE_ACTION_REMOVE;
   req.order  = g_ticket[idx];
   bool ok = OrderSend(req, res);
   if(!ok)
      PrintFormat("CANCEL %I64u (ticket %I64u) failed (err %d)",
                  cmdId, g_ticket[idx], GetLastError());
   ulong held = g_ticket[idx];
   TrackFree(idx);
   // release the engine gate now (CANCELLED maps to REJECTED engine-side)
   SendReport(cmdId, "CANCELLED", 0.0,
              SymbolInfoDouble(g_trade_symbol, SYMBOL_BID), held);
  }

void OnTradeTransaction(const MqlTradeTransaction &trans,
                        const MqlTradeRequest &request,
                        const MqlTradeResult &result)
  {
   if(trans.type == TRADE_TRANSACTION_ORDER_ADD)
     {
      // bind the async command to its real ticket (FIFO order — one
      // order in flight at a time: engine paces via risk spacing)
      ulong cmdId = 0, tSent = 0, tRecv = 0;
      double reqPx = 0.0;
      if(TrackPopPending(cmdId, tSent, tRecv, reqPx))
        {
         TrackBind(cmdId, trans.order, tSent, tRecv, reqPx);
         // L1: order is now accepted into the market — record accept time.
         int bslot = TrackFindByTicket(trans.order);
         if(bslot >= 0) g_tAccept[bslot] = GetMicrosecondCount();
         PrintFormat("⚡ ORDER %I64u accepted as order %I64u", cmdId, trans.order);
         if(OrderSelect(trans.order))
           {
            long ot = OrderGetInteger(ORDER_TYPE);
            if(ot == ORDER_TYPE_BUY_LIMIT || ot == ORDER_TYPE_SELL_LIMIT ||
               ot == ORDER_TYPE_BUY_STOP  || ot == ORDER_TYPE_SELL_STOP)
              {
               // resting order acknowledged: engine keeps its watchdog armed
               SendReport(cmdId, "NEW", OrderGetDouble(ORDER_VOLUME_CURRENT),
                          OrderGetDouble(ORDER_PRICE_OPEN), trans.order,
                          tRecv, g_tAccept[bslot]);
              }
           }
        }
      return;
     }

   if(trans.type == TRADE_TRANSACTION_ORDER_DELETE)
     {
      // rejected orders land in history immediately (async rejects too)
      long state = -1;
      if(HistoryOrderSelect(trans.order))
         state = HistoryOrderGetInteger(trans.order, ORDER_STATE);
      if(state == ORDER_STATE_REJECTED)
        {
         int idx = TrackFindByTicket(trans.order);
         if(idx >= 0)
           {
            PrintFormat("❌ ORDER %I64u (ticket %I64u) REJECTED",
                        g_cmdId[idx], trans.order);
            SendReport(g_cmdId[idx], "REJECTED", 0.0,
                       SymbolInfoDouble(g_trade_symbol, SYMBOL_BID), 0,
                       g_tRecv[idx], g_tAccept[idx], GetMicrosecondCount());
            TrackFree(idx);
           }
        }
      return;
     }

   if(trans.type != TRADE_TRANSACTION_DEAL_ADD) return;

   ulong dealTicket = trans.deal;
   if(!HistoryDealSelect(dealTicket)) return;
   ulong orderTicket = HistoryDealGetInteger(dealTicket, DEAL_ORDER);
   ulong posTicket   = HistoryDealGetInteger(dealTicket, DEAL_POSITION_ID);

   int idx = TrackFindByTicket(orderTicket);
   if(idx < 0) return;                       // not an order we sent

   double dealLots  = HistoryDealGetDouble(dealTicket, DEAL_VOLUME);
   double dealPrice = HistoryDealGetDouble(dealTicket, DEAL_PRICE);
   ulong  cmdId     = g_cmdId[idx];

   PrintFormat("🎯 ORDER %I64u filled %.2f @ %.8f (pos %I64u) | %.3f ms",
               cmdId, dealLots, dealPrice, posTicket,
               (GetMicrosecondCount() - g_tSent[idx]) / 1000.0);

   SendReport(cmdId, "FILLED", dealLots, dealPrice, posTicket,
              g_tRecv[idx], g_tAccept[idx], GetMicrosecondCount(),
              g_reqPx[idx]);
   TrackFree(idx);
  }

//-------------------------------------------------------------------
double NormalizeVolume(double vol)
  {
   double step   = SymbolInfoDouble(g_trade_symbol, SYMBOL_VOLUME_STEP);
   double minLot = SymbolInfoDouble(g_trade_symbol, SYMBOL_VOLUME_MIN);
   if(step <= 0) step = 0.01;
   double norm = MathFloor(vol / step + 0.5) * step;
   if(norm < minLot) return 0.0;
   return norm;
  }
//+------------------------------------------------------------------+
