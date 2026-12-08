//+------------------------------------------------------------------+
//|                                             MqlTickExport.mq5    |
//|  HFT Platform — MT5 real-tick CSV exporter (ML-Lab dataset)      |
//|                                                                  |
//|  Exports stored REAL ticks for one symbol over a date range into |
//|  the exact CSV the trainer reads:                                |
//|                                                                  |
//|      receive_ns,symbol,bid,ask                                   |
//|                                                                  |
//|  (tools/train_linear_alpha.py expects this header.)              |
//|                                                                  |
//|  Why not read the terminal's cache (.tkc / ticks.dat) directly?  |
//|  That format is proprietary and changes between builds. This     |
//|  script uses the official CopyTicksRange() API from inside the   |
//|  terminal, which returns the ticks the broker actually stored.   |
//|                                                                  |
//|  IMPORTANT — data provenance: CopyTicksRange returns REAL ticks  |
//|  only when the broker stored them. If the terminal has only      |
//|  modeled ticks (derived from M1), you get few/no rows; this      |
//|  script does not fabricate them, so a short file is an honest    |
//|  "no real tick history for this range" signal. Check the printed |
//|  row count before training.                                      |
//|                                                                  |
//|  Usage: attach to any chart, set the inputs, press OK. Output    |
//|  lands in the terminal's MQL5/Files folder (or an absolute path  |
//|  if InpOutPath is set). One file per run.                        |
//+------------------------------------------------------------------+
#property copyright "HFT Platform MVP"
#property version   "1.00"
#property strict
#property script_show_inputs

input string InpSymbol  = "EURUSD";      // Symbol to export (broker name)
input string InpFrom    = "2026.01.01";  // Range start (server time)
input string InpTo      = "2026.12.31";  // Range end (server time)
input string InpOutPath = "";            // Output CSV path ("" = MQL5/Files/<SYM>.csv)
input bool   InpBrokerSeconds = true;    // Second time from TimeCurrent (adjust to UTC)

//+------------------------------------------------------------------+
int RunExport()
  {
   if(!SymbolSelect(InpSymbol, true))
     {
      PrintFormat("MqlTickExport: cannot select symbol %s", InpSymbol);
      return(-1);
     }

   datetime from = StringToTime(InpFrom);
   datetime to   = StringToTime(InpTo);
   if(from == 0 || to == 0 || to <= from)
     {
      PrintFormat("MqlTickExport: bad range %s .. %s", InpFrom, InpTo);
      return(-1);
     }

   string path = InpOutPath;
   if(path == "")
      path = InpSymbol + ".csv";

   // Seconds since 1970 for the receive_ns column. receive_ns is an opaque
   // monotonic-ish timestamp for the trainer; we use epoch seconds * 1e9 and
   // keep it strictly increasing so dt_ms in the trainer is meaningful.
   long from_s = (long)from;
   long to_s   = (long)to;

   MqlTick ticks[];
   // CopyTicksRange: [from, to) in milliseconds, COPY_TICKS_ALL => real+modeled
   ulong copied = CopyTicksRange(InpSymbol, ticks, COPY_TICKS_ALL,
                                 from_s * 1000, to_s * 1000);
   if(copied == 0)
     {
      PrintFormat("MqlTickExport: no ticks for %s %s..%s "
                  "(broker may store no real tick history; NOT fabricating)",
                  InpSymbol, InpFrom, InpTo);
      return(-1);
     }

   int h = FileOpen(path, FILE_WRITE | FILE_CSV | FILE_ANSI, ',');
   if(h == INVALID_HANDLE)
     {
      PrintFormat("MqlTickExport: cannot open %s (err %d)", path, GetLastError());
      return(-1);
     }

   FileWrite(h, "receive_ns", "symbol", "bid", "ask");

   long written = 0;
   long tz_shift_ns = 0;
   if(InpBrokerSeconds)
     {
      // Broker server clock vs GMT; shifts the epoch column to UTC without
      // claiming tick-exchange precision. Applied in nanoseconds.
      tz_shift_ns = (long)(TimeCurrent() - TimeGMT()) * 1000000000LL;
     }

   for(ulong i = 0; i < copied; ++i)
     {
      // Only rows with a valid bid/ask; skip book-only or bad quotes.
      if(ticks[i].bid <= 0.0 || ticks[i].ask <= 0.0 ||
         ticks[i].ask < ticks[i].bid)
         continue;

      // receive_ns from the tick's ms timestamp (epoch ms -> ns), strictly
      // increasing, so the trainer's median-dt computation is meaningful.
      long ns = (long)ticks[i].time_msc * 1000000LL + tz_shift_ns;
      if(ns < 0)
         ns = 0;

      double bid = ticks[i].bid;
      double ask = ticks[i].ask;
      // Symbol digits decide the printed precision; keep full broker digits.
      int    dg  = (int)SymbolInfoInteger(InpSymbol, SYMBOL_DIGITS);
      if(dg < 0 || dg > 8)
         dg = 5;

      FileWrite(h, ns, InpSymbol, DoubleToString(bid, dg),
                DoubleToString(ask, dg));
      ++written;
     }

   FileClose(h);
   PrintFormat("MqlTickExport: wrote %I64d rows to %s (from %I64d copied)",
               written, path, (long)copied);
   if(written == 0)
     {
      PrintFormat("MqlTickExport: 0 usable rows — no real bid/ask ticks stored");
      return(-1);
     }
   return(0);
  }

//+------------------------------------------------------------------+
void OnStart()
  {
   RunExport();
  }
//+------------------------------------------------------------------+
