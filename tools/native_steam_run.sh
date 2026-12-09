#!/bin/sh
# Steam entry point; explicitly start the existing private launcher.
set -eu
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec /usr/bin/python3 "$script_dir/native_steam_run.py" "$@"
