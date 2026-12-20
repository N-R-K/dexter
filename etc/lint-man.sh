#!/bin/sh

report() { printf "%s\n" "$*" >&2; }

if grep -qF '\f' etc/dexter.1; then
	report "etc/dexter.1: mark emphasis with the GNU line macros" \
	       "(.B, .I, .BR, .IR, .BI, .RB, e.g.), one per source line; no \f escapes"
	exit 1
fi
