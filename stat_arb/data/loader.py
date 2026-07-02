"""
data/loader.py — paired adjusted-close loader for stat-arb research.

Public API:
    load_pair(ticker_a, ticker_b, start, end) -> pd.DataFrame
        columns: date (index), close_a, close_b

Design notes:
  * Adjusted close (yfinance auto_adjust=True) — splits/dividends folded in,
    which is what cointegration math requires.
  * Inner-join alignment: a date survives only if BOTH tickers have a bar.
  * Result is cached to data/cache/ as CSV so repeated runs never re-download.
  * Hard failure (ValueError) — never a silent empty frame — if < 500 bars.
"""

from __future__ import annotations

import os
import warnings

import pandas as pd
import yfinance as yf

_HERE = os.path.dirname(os.path.abspath(__file__))
_CACHE_DIR = os.path.join(_HERE, "cache")

MIN_BARS = 500
GAP_TRADING_DAYS = 3  # report runs longer than this many missing trading days


def _cache_path(ticker_a: str, ticker_b: str, start: str, end: str) -> str:
    safe = f"{ticker_a}_{ticker_b}_{start}_{end}".replace("/", "-").replace(":", "")
    return os.path.join(_CACHE_DIR, f"{safe}.csv")


def _report_gaps(idx: pd.DatetimeIndex) -> list[tuple[str, str, int]]:
    """Consecutive present-bar pairs separated by more than GAP_TRADING_DAYS
    trading days (business days between them, minus the 1 step we expect).
    Returns (prev_date, next_date, missing_trading_days) for each gap."""
    gaps = []
    days = idx.values
    for i in range(1, len(days)):
        prev = pd.Timestamp(days[i - 1])
        cur = pd.Timestamp(days[i])
        # business days strictly between prev and cur = missing trading days
        missing = int(
            pd.bdate_range(prev, cur).size - 2
        )  # subtract the two endpoints
        if missing > GAP_TRADING_DAYS:
            gaps.append((prev.date().isoformat(), cur.date().isoformat(), missing))
    return gaps


def load_pair(ticker_a: str, ticker_b: str, start: str, end: str) -> pd.DataFrame:
    """Download (or load cached) aligned adjusted closes for a pair.

    Returns a DataFrame indexed by date with columns ``close_a`` (ticker_a) and
    ``close_b`` (ticker_b). Prints a summary and raises ValueError on < 500 bars.
    """
    os.makedirs(_CACHE_DIR, exist_ok=True)
    cache = _cache_path(ticker_a, ticker_b, start, end)

    if os.path.exists(cache):
        df = pd.read_csv(cache, parse_dates=["date"]).set_index("date")
        source = f"cache ({os.path.relpath(cache, _HERE)})"
    else:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            raw = yf.download(
                [ticker_a, ticker_b],
                start=start,
                end=end,
                auto_adjust=True,   # adjusted OHLC; 'Close' is the adjusted close
                progress=False,
            )
        if raw is None or raw.empty:
            raise ValueError(
                f"load_pair: yfinance returned no data for {ticker_a}/{ticker_b} "
                f"{start}..{end} (network/symbol problem)."
            )
        close = raw["Close"]  # columns are the tickers
        if ticker_a not in close.columns or ticker_b not in close.columns:
            raise ValueError(
                f"load_pair: missing a ticker in the download "
                f"(got {list(close.columns)})."
            )
        df = pd.DataFrame(
            {"close_a": close[ticker_a], "close_b": close[ticker_b]}
        )
        df.index.name = "date"
        df = df.dropna()  # inner alignment: drop any date missing either series
        df.to_csv(cache)
        source = "yfinance (downloaded + cached)"

    df = df.dropna()
    if len(df) < MIN_BARS:
        raise ValueError(
            f"load_pair: only {len(df)} aligned bars for {ticker_a}/{ticker_b} "
            f"({start}..{end}); need >= {MIN_BARS}. Refusing to proceed on too "
            f"little data."
        )

    # Validate identical index (true by construction after the join, asserted here).
    assert df["close_a"].index.equals(df["close_b"].index), "index misalignment"

    gaps = _report_gaps(df.index)
    print(f"load_pair: {ticker_a}/{ticker_b}  <- {source}")
    print(f"  range : {df.index[0].date()} .. {df.index[-1].date()}")
    print(f"  bars  : {len(df)} aligned trading days")
    if gaps:
        print(f"  gaps  : {len(gaps)} run(s) of > {GAP_TRADING_DAYS} missing "
              f"trading days:")
        for prev, cur, miss in gaps[:10]:
            print(f"            {prev} -> {cur}  ({miss} missing)")
        if len(gaps) > 10:
            print(f"            ... and {len(gaps) - 10} more")
    else:
        print(f"  gaps  : none > {GAP_TRADING_DAYS} consecutive trading days")
    return df


if __name__ == "__main__":
    load_pair("SPY", "QQQ", "2010-01-01", "2026-06-01")
