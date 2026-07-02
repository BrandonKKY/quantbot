import ccxt
import os
from dotenv import load_dotenv

load_dotenv()

exchange = ccxt.okx({
    'apiKey': os.getenv('OKX_PAPER_API_KEY'),
    'secret': os.getenv('OKX_PAPER_SECRET_KEY'),
    'password': os.getenv('OKX_PAPER_PASSPHRASE'),
    'sandbox': True
})

try:
    balance = exchange.fetch_balance()
    usdt = balance['USDT']['total']
    print(f"OKX Paper connection successful")
    print(f"Demo USDT balance: {usdt}")
except Exception as e:
    print(f"OKX Paper connection failed: {e}")