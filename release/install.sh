#!/bin/sh
set -eu
folder=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd)
exec python3 -IB "$folder/bankctl" install "$@"
