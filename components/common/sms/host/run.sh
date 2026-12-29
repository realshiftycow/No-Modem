#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Host test of components/common/sms: sh components/common/sms/host/run.sh [-fsanitize=address,undefined]
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d "${TMPDIR:-/tmp}/sms.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -Iinclude "$@" host/sms_test.c sms.c -o "$tmp/sms_test"
"$tmp/sms_test"