#!/usr/bin/env bash
# OD-8 / 1.6d: everything a D1 or D2 number depends on. Paste the output next
# to every recorded result.
DIR="${1:-.}"
echo "date:        $(date -Is)"
echo "git:         $(git -C "$(dirname "$0")/.." rev-parse --short HEAD 2>/dev/null)$(git -C "$(dirname "$0")/.." diff --quiet 2>/dev/null || echo '-dirty')"
echo "kernel:      $(uname -srm)"
echo "os:          $(. /etc/os-release && echo "$PRETTY_NAME")"
echo "cpu:         $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)"
echo "filesystem:  $(findmnt -no FSTYPE,SOURCE,OPTIONS -T "$DIR")"
SRC=$(findmnt -no SOURCE -T "$DIR")
echo "block dev:   $(lsblk -no NAME,TYPE,MODEL,ROTA,SIZE "$SRC" 2>/dev/null | head -1)"
echo "stack:       $(lsblk -s -no NAME,TYPE "$SRC" 2>/dev/null | xargs)"
echo "compiler:    $(${CXX:-c++} --version | head -1)"
