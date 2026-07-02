"""
data/crypto_loader.py — paired hourly OHLCV loader for crypto stat-arb research.

Public API:
    load_crypto_pair(symbol_a, symbol_b, timeframe='1h',
                     start='2020-01-01', end='2026-06-01',
                     exchange='binanceus') -> pd.DataFrame
        columns: timestamp (index), close_a, close_b, volume_a, volume_b

Mirrors data/loader.py's contract (inner-join alignment, CSV cache, hard failure
on too little data) but for 24/7 crypto markets pulled via ccxt.

IMPORTANT — exchange choice (Binance geo-block):
  The brief specifies Binance's public API. From this machine's location
  api.binance.com returns HTTP 451 ("restricted location"), so the *.com endpoint
  is unreachable. We therefore default to **Binance.US** ('binanceus'), which is
  the faithful substitute: the same Binance spot venue family and token ecosystem
  (native BNB listing), public OHLCV with no API key, and a ~0.10% spot taker fee
  — so the 0.20% round-trip cost assumption is unchanged. The exchange is a
  parameter; pass exchange='binance' from an unrestricted location to use .com.
  Per-symbol history starts at each coin's real Binance.US listing date (e.g.
  SOL 2020-09, AVAX 2021-11, LINK 2022-01) — all still multi-year hourly.

Look-ahead note: this module only *loads* prices; it does no shifting or
normalization. All look-ahead handling lives in research.cointegration
(z-score .shift(1)) and downstream code, identical to the equity path.
"""

from __future__ import annotations

import os
import time

import pandas as pd

try:
    import ccxt
except ImportError as exc:  # pragma: no cover
    raise ImportError("crypto_loader requires ccxt: pip install ccxt") from exc

_HERE = os.path.dirname(os.path.abspath(__file__))
_CACHE_DIR = os.path.join(_HERE, "crypto_cache")

MIN_BARS = 2000
GAP_HOURS = 24          # report runs longer than this many missing hours
_REQUEST_SLEEP = 0.25   # extra courtesy sleep between paginated requests (s)
_PAGE_LIMIT = 1000      # Binance returns max 1000 bars per OHLCV request


def _safe(s: str) -> str:
    return s.replace("/", "-").replace(":", "")


def _sym_cache_path(exchange: str, symbol: str, timeframe: str,
                    start: str, end: str) -> str:
    name = f"_sym_{exchange}_{_safe(symbol)}_{timeframe}_{start}_{end}.csv"
    return os.path.join(_CACHE_DIR, name)


def _pair_cache_path(exchange: str, a: str, b: str, timeframe: str,
                     start: str, end: str) -> str:
    name = f"{_safe(a)}_{_safe(b)}_{timeframe}_{start}_{end}_{exchange}.csv"
    return os.path.join(_CACHE_DIR, name)


def _fetch_symbol_paginated(ex, symbol: str, timeframe: str,
                            since_ms: int, end_ms: int) -> pd.DataFrame:
    """Page through fetch_ohlcv from since_ms up to end_ms (Binance caps at 1000
    bars/request, so multi-year history needs pagination). Returns a tz-naive
    UTC-indexed DataFrame with close + volume."""
    tf_ms = ex.parse_timeframe(timeframe) * 1000
    rows: list = []
    cur = since_ms
    while cur < end_ms:
        batch = ex.fetch_ohlcv(symbol, timeframe, since=cur, limit=_PAGE_LIMIT)
        if not batch:
            break
        rows.extend(batch)
        last_ts = batch[-1][0]
        if last_ts < cur:        # no forward progress — stop (defensive)
            break
        cur = last_ts + tf_ms
        if last_ts >= end_ms:
            break
        time.sleep(_REQUEST_SLEEP)

    if not rows:
        return pd.DataFrame(columns=["close", "volume"])
    df = pd.DataFrame(rows, columns=["ts", "open", "high", "low", "close",
                                     "volume"])
    df = df.drop_duplicates(subset="ts").sort_values("ts")
    df = df[(df["ts"] >= since_ms) & (df["ts"] < end_ms)]
    idx = pd.to_datetime(df["ts"], unit="ms", utc=True).dt.tz_convert(None)
    out = pd.DataFrame({"close": df["close"].values,
                        "volume": df["volume"].values}, index=idx)
    out.index.name = "timestamp"
    return out


def _load_symbol(ex, exchange: str, symbol: str, timeframe: str,
                 start: str, end: str) -> pd.DataFrame:
    """One symbol's hourly close+volume, cached to crypto_cache so the same coin
    isn't re-downloaded across multiple pairs (BTC appears in several pairs)."""
    os.makedirs(_CACHE_DIR, exist_ok=True)
    cache = _sym_cache_path(exchange, symbol, timeframe, start, end)
    if os.path.exists(cache):
        df = pd.read_csv(cache, parse_dates=["timestamp"]).set_index("timestamp")
        return df

    since_ms = ex.parse8601(f"{start}T00:00:00Z")
    end_ms = ex.parse8601(f"{end}T00:00:00Z")
    df = _fetch_symbol_paginated(ex, symbol, timeframe, since_ms, end_ms)
    df.to_csv(cache)
    return df


def _report_gaps(idx: pd.DatetimeIndex, timeframe: str) -> list[tuple[str, str, int]]:
    """Consecutive bars separated by more than GAP_HOURS missing hourly steps.
    Crypto trades 24/7, so any gap is genuinely missing data (not a weekend)."""
    if timeframe != "1h":
        return []
    gaps = []
    vals = idx.values
    for i in range(1, len(vals)):
        prev = pd.Timestamp(vals[i - 1])
        cur = pd.Timestamp(vals[i])
        missing = int((cur - prev) / pd.Timedelta(hours=1)) - 1
        if missing > GAP_HOURS:
            gaps.append((prev.isoformat(), cur.isoformat(), missing))
    return gaps


def load_crypto_pair(symbol_a: str, symbol_b: str, timeframe: str = "1h",
                     start: str = "2020-01-01", end: str = "2026-06-01",
                     exchange: str = "binanceus") -> pd.DataFrame:
    """Download (or load cached) aligned hourly closes+volumes for a crypto pair.

    Returns a DataFrame indexed by ``timestamp`` (UTC, tz-naive) with columns
    ``close_a``/``close_b`` and ``volume_a``/``volume_b``. Prints a summary and
    raises ValueError on fewer than MIN_BARS (2000) aligned bars.
    """
    os.makedirs(_CACHE_DIR, exist_ok=True)
    pair_cache = _pair_cache_path(exchange, symbol_a, symbol_b, timeframe,
                                  start, end)

    if os.path.exists(pair_cache):
        df = pd.read_csv(pair_cache, parse_dates=["timestamp"]).set_index(
            "timestamp")
        source = f"cache ({os.path.relpath(pair_cache, _HERE)})"
    else:
        if not hasattr(ccxt, exchange):
            raise ValueError(f"load_crypto_pair: unknown ccxt exchange "
                             f"'{exchange}'.")
        ex = getattr(ccxt, exchange)({"enableRateLimit": True})
        ex.load_markets()
        for sym in (symbol_a, symbol_b):
            if sym not in ex.symbols:
                raise ValueError(
                    f"load_crypto_pair: {sym} not listed on {exchange} "
                    f"(available example: {'BTC/USDT' in ex.symbols}).")
        da = _load_symbol(ex, exchange, symbol_a, timeframe, start, end)
        db = _load_symbol(ex, exchange, symbol_b, timeframe, start, end)
        df = pd.DataFrame({
            "close_a": da["close"], "close_b": db["close"],
            "volume_a": da["volume"], "volume_b": db["volume"],
        })
        df.index.name = "timestamp"
        df = df.dropna()  # inner alignment: keep an hour only if BOTH have a bar
        df.to_csv(pair_cache)
        source = f"{exchange} via ccxt (downloaded + cached)"

    df = df.dropna()
    if len(df) < MIN_BARS:
        raise ValueError(
            f"load_crypto_pair: only {len(df)} aligned bars for "
            f"{symbol_a}/{symbol_b} ({start}..{end}); need >= {MIN_BARS}. "
            f"Refusing to proceed on too little data.")

    assert df["close_a"].index.equals(df["close_b"].index), "index misalignment"

    # 24/7 expectation: missing hours = expected continuous steps - observed.
    span = df.index[-1] - df.index[0]
    expected = int(span / pd.Timedelta(hours=1)) + 1 if timeframe == "1h" else len(df)
    missing = max(0, expected - len(df))
    gaps = _report_gaps(df.index, timeframe)

    print(f"load_crypto_pair: {symbol_a}/{symbol_b}  <- {source}")
    print(f"  exchange : {exchange}  timeframe : {timeframe}")
    print(f"  range    : {df.index[0]} .. {df.index[-1]}  (UTC)")
    print(f"  bars     : {len(df)} aligned hourly bars")
    if timeframe == "1h":
        print(f"  missing  : {missing} hours vs a continuous 24/7 clock "
              f"({missing / max(expected,1) * 100:.2f}%)")
    if gaps:
        print(f"  gaps     : {len(gaps)} run(s) of > {GAP_HOURS} missing hours:")
        for prev, cur, miss in gaps[:10]:
            print(f"             {prev} -> {cur}  ({miss} missing)")
        if len(gaps) > 10:
            print(f"             ... and {len(gaps) - 10} more")
    else:
        print(f"  gaps     : none > {GAP_HOURS} consecutive missing hours")
    return df


if __name__ == "__main__":
    # Verify the loader on BTC/ETH before anything downstream (Task 1).
    d = load_crypto_pair("BTC/USDT", "ETH/USDT", "1h",
                         "2020-01-01", "2026-06-01")
    print("\nfirst bar:")
    print(d.iloc[0])
    print("\nlast bar:")
    print(d.iloc[-1])
