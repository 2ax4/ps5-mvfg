"""Local settings for the PC tools, kept out of git: the console's address and where your copies of the game's
eboot and of Lossless.dll are. Each comes from an environment variable, or from native/tools/local.json (copy
local.example.json to local.json and fill it in):
  host          PS5_HOST       the console's IP address
  eboot         PS5_EBOOT      the decrypted eboot.elf the eboot_* tools read
  lossless_dll  LOSSLESS_DLL   your Lossless.dll
"""
import json, os, sys

_ENV = {"host": "PS5_HOST", "eboot": "PS5_EBOOT", "lossless_dll": "LOSSLESS_DLL"}
_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "local.json")


def value(key):
    v = os.environ.get(_ENV[key])
    if not v and os.path.exists(_FILE):
        with open(_FILE, encoding="utf-8") as f:
            v = json.load(f).get(key)
    return v or None


def require(key):
    v = value(key)
    if not v:
        sys.exit('%s is not set: use the environment variable %s, or "%s" in %s (see local.example.json)'
                 % (key, _ENV[key], key, _FILE))
    return v


def require_host(host=None):
    return host or require("host")
