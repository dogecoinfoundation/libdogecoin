#!/bin/sh
set -eu
exec python3 "$(dirname "$0")/pqc_v2_mainnet.py" --algorithm raccoong "$@"
