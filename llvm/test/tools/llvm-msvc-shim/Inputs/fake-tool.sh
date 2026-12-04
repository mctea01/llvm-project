#!/bin/sh
printf "fake tool: "
for a in "$@"; do printf "%s|" "$a"; done
echo
exit 3
