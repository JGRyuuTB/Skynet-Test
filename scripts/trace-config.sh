#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# trace-config.sh -- optional tracing support for test builds.
#
#   trace-config.sh enable <out/.config>   turn ftrace on in a resolved .config
#   trace-config.sh check  <out/.config>   verify the result after `make olddefconfig`
#
# Only the optional "tracing" build calls this script (workflow input `tracing`,
# off by default). Normal Vanilla/BakaSU builds never run it.
#
# Why: without tracing support the tracepoints (sched_switch, sched_wakeup,
# cpu_frequency, cpu_idle, ...) are compiled out, so perfetto/atrace record
# nothing. In this tree CONFIG_FTRACE alone does NOT pull in CONFIG_TRACING:
# TRACING is selected by tracers (via GENERIC_TRACER). We enable SCHED_TRACER,
# the lightest one, which also provides the wakeup-latency tracer (useful for
# notification lag). tracefs is built with CONFIG_TRACING (fs/Makefile) and does
# not need CONFIG_DEBUG_FS. The function tracer is NOT enabled (it costs
# performance and conflicts with LTO). CONFIG_UPROBE_EVENTS defaults to y once
# FTRACE is on; it is switched off unless the config already had it.

set -euo pipefail

MODE="${1:?usage: trace-config.sh enable|check <.config>}"
CONFIG="${2:?usage: trace-config.sh enable|check <.config>}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

[ -s "$CONFIG" ] || { echo "::error::trace-config: $CONFIG is missing or empty"; exit 1; }

value() { # value CONFIG_X -> y | n | <missing>
	if grep -q "^$1=" "$CONFIG"; then
		sed -n "s/^$1=//p" "$CONFIG" | tail -n 1
	elif grep -q "^# $1 is not set" "$CONFIG"; then
		echo n
	else
		echo "<missing>"
	fi
}

case "$MODE" in
enable)
	"$HERE/config" --file "$CONFIG" -e FTRACE -e SCHED_TRACER
	# Do not let FTRACE drag uprobes in by default (only if it was not already on)
	if [ "$(value CONFIG_UPROBE_EVENTS)" != "y" ]; then
		"$HERE/config" --file "$CONFIG" -d UPROBE_EVENTS
	fi
	echo "trace-config: FTRACE + SCHED_TRACER requested (run 'make olddefconfig' next)"
	;;
check)
	fail=0
	# What tracing needs
	for s in FTRACE SCHED_TRACER TRACING EVENT_TRACING TRACEPOINTS; do
		v="$(value "CONFIG_$s")"
		if [ "$v" != "y" ]; then
			echo "::error::trace-config: CONFIG_$s is '$v' after olddefconfig (tracing is not active)"
			fail=1
		fi
	done
	# What tracing must not switch off
	for s in LTO_CLANG THINLTO SHADOW_CALL_STACK; do
		v="$(value "CONFIG_$s")"
		if [ "$v" != "y" ]; then
			echo "::error::trace-config: enabling tracing turned CONFIG_$s into '$v'"
			fail=1
		fi
	done
	[ "$fail" -eq 0 ] || exit 1
	echo "trace-config: tracing is active (FTRACE, SCHED_TRACER, TRACING, EVENT_TRACING, TRACEPOINTS); LTO, ThinLTO and SCS unchanged"
	;;
*)
	echo "usage: trace-config.sh enable|check <.config>" >&2
	exit 2
	;;
esac
