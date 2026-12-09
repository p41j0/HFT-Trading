//+------------------------------------------------------------------+
//|                                             MqlTickExport.mq5    |
//|  HFT Platform — MT5 real-tick CSV exporter (ML-Lab dataset)      |
//|  TYPE: Expert Advisor (EA) — lives in MQL5/Experts, not Scripts. |
//|                                                                  |
//|  Why an EA, not a script?                                           |
//|    Scripts sit in MQL5/Scripts and run once from the Navigator;    |
//|    they were not running in this setup. An EA attaches to a chart  |
//|    (Algo Trading enabled) and exports on init, which is the path  |
//|    already proven to work (the price feeder EA). One export per   |
//|    attach; detach to stop (it does nothing on tick).              |
//|                                                                  |
//|  Exports stored REAL ticks for one symbol over a date range into  |
//|  the exact CSV the trainer reads:                                 |
//|                                                                  |
//|      receive_ns,symbol,bid,ask                                    |
//|                                                                  |
//|  (tools/train_linear_alpha.py expects this header.)               |
//|                                                                  |
//|  TIME (single time base = UTC):                                   |
//|    MT5 stores tick.time_msc in SERVER time (e.g. Exness UTC+2 DST,|
//|    ICMarkets UTC+2 DST). Every downstream consumer (trainer,      |
//|    aligner, backtest) assumes ONE base: UTC epoch nanoseconds.    |
//|    This EA normalises EACH terminal to UTC before writing, so     |
//|    two brokers' streams align without any per-file offset config: |
//|        utc_ms = server_ms - (server_now - gmt_now)                |
//|    i.e. tz_shift_ns = -(TimeCurrent() - TimeGMT()) * 1e9.          |
//|    (The earlier version added the offset — wrong sign — which     |
//|     shifted UTC+2 files +4h; fixed here.)                          |
//|                                                                  |
//|  Data provenance: CopyTicksRange returns REAL ticks only when the |
//|  broker stored them. Modeled (M1-derived) ticks are not written as|
//|  if real; a short file honestly means "little real history".      |
//+------------------------------------------------------------------+
#property copyright "HFT Platform MVP"
#property version   "1.10"
#property strict
#property description "Exports MT5 real ticks to ticks/<SYM>.csv (receive_ns,symbol,bid,ask, UTC)."

input string InpSymbol  = "EURUSD";      // Symbol to export (broker name, e.g. XAUUSDm)
input string InpFrom    = "2026.01.01";  // Range start (server date)
input string InpTo      = "2026.12.31";  // Range end (server date)
input string InpOutPath = "";            // Output CSV ("" = MQL5/Files/<SYM>_<SERVER>.csv)

//+------------------------------------------------------------------+
// Normalise a server-time millisecond stamp to UTC milliseconds.
// server_now - gmt_now is the broker offset (e.g. +7200000 for UTC+2).
// UTC = server - offset. So the millisecond adjustment is negative offset.
//+------------------------------------------------------------------+
long ServerMsToUtcMs(long server_ms, long offset_ms)
  {
   long utc = server_ms - offset_ms;
   return(utc < 0 ? 0 : utc);
  }

//+------------------------------------------------------------------+
int OnInit()
  {
   if(!SymbolSelect(InpSymbol, true))
     {
      PrintFormat("MqlTickExport: cannot select symbol %s", InpSymbol);
      return(INIT_FAILED);
     }

   datetime from = StringToTime(InpFrom);
   datetime to   = StringToTime(InpTo);
   if(from == 0 || to == 0 || to <= from)
     {
      PrintFormat("MqlTickExport: bad range %s .. %s", InpFrom, InpTo);
      return(INIT_FAILED);
     }

   string path = InpOutPath;
   if(path == "")
     {
      // Default filename = <SYMBOL>_<SERVER>_<YYYYMMDD-HHMMSS>.csv so that
      // different brokers (same symbol name) AND repeated exports of the same
      // symbol never overwrite each other when collected into one folder.
      string server = AccountInfoString(ACCOUNT_SERVER);
      StringReplace(server, " ", "_");
      StringReplace(server, "\\", "_");
      StringReplace(server, "/", "_");
      StringReplace(server, ":", "_");
      MqlDateTime dt_now;
      TimeToStruct(TimeLocal(), dt_now);
      string stamp = StringFormat("%04d%02d%02d-%02d%02d%02d",
                                  dt_now.year, dt_now.mon, dt_now.day,
                                  dt_now.hour, dt_now.min, dt_now.sec);
      string sym = InpSymbol;
      StringReplace(sym, " ", "_");
      path = sym + "_" + server + "_" + stamp + ".csv";
     }

   MqlTick ticks[];
   ulong copied = CopyTicksRange(InpSymbol, ticks, COPY_TICKS_ALL,
                                 (long)from * 1000, (long)to * 1000);
   if(copied == 0)
     {
      PrintFormat("MqlTickExport: no ticks for %s %s..%s "
                  "(broker may store no real tick history; NOT fabricating)",
                  InpSymbol, InpFrom, InpTo);
      return(INIT_FAILED);
     }

   int h = FileOpen(path, FILE_WRITE | FILE_CSV | FILE_ANSI, ',');
   if(h == INVALID_HANDLE)
     {
      PrintFormat("MqlTickExport: cannot open %s (err %d)", path, GetLastError());
      return(INIT_FAILED);
     }

   FileWrite(h, "receive_ns", "symbol", "bid", "ask");

   // Broker offset in milliseconds: server time minus GMT, measured once.
   const long offset_ms = (long)(TimeCurrent() - TimeGMT()) * 1000;
   PrintFormat("MqlTickExport: broker offset vs UTC = %.2f h (normalising to UTC)",
               (double)offset_ms / 3600000.0);

   int dg = (int)SymbolInfoInteger(InpSymbol, SYMBOL_DIGITS);
   if(dg < 0 || dg > 8)
      dg = 5;

   long written = 0;
   for(ulong i = 0; i < copied; ++i)
     {
      if(ticks[i].bid <= 0.0 || ticks[i].ask <= 0.0 ||
         ticks[i].ask < ticks[i].bid)
         continue;

      const long utc_ms = ServerMsToUtcMs((long)ticks[i].time_msc, offset_ms);
      const long ns     = utc_ms * 1000000LL; // ms -> ns, one UTC base
      FileWrite(h, ns, InpSymbol, DoubleToString(ticks[i].bid, dg),
                DoubleToString(ticks[i].ask, dg));
      ++written;
     }

   FileClose(h);
   PrintFormat("MqlTickExport: wrote %I64d rows to %s (from %I64d copied, UTC)",
               written, path, (long)copied);
   if(written == 0)
      return(INIT_FAILED);
   return(INIT_SUCCEEDED);
  }

//+------------------------------------------------------------------+
// One-shot: the export happens on attach (OnInit). Nothing per tick.
void OnTick() {}
//+------------------------------------------------------------------+
void OnDeinit(const int reason) {}
//+------------------------------------------------------------------+
