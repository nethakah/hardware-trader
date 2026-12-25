#!/usr/bin/env bash
set -e
PKGS="rtl/msg_pkg.sv" # packages first bc we reference those types
FLAGS="--lint-only -Wall --assert +define+SIM"

verilator $FLAGS --top-module top $PKGS rtl/skid_buffer.sv rtl/async_fifo.sv rtl/moldudp_deframer.sv rtl/itch_parser.sv rtl/order_book.sv rtl/trade_signal.sv rtl/risk_gate.sv rtl/top_csr.sv rtl/top.sv
verilator $FLAGS --top-module itch_parser $PKGS rtl/skid_buffer.sv rtl/itch_parser.sv
verilator $FLAGS --top-module moldudp_deframer $PKGS rtl/moldudp_deframer.sv
verilator $FLAGS --top-module order_book $PKGS rtl/order_book.sv
verilator $FLAGS --top-module trade_signal $PKGS rtl/trade_signal.sv
verilator $FLAGS --top-module risk_gate rtl/risk_gate.sv
verilator $FLAGS --top-module top_csr rtl/top_csr.sv
verilator $FLAGS --top-module async_fifo rtl/async_fifo.sv
verilator $FLAGS --top-module skid_buffer rtl/skid_buffer.sv

# a depth that isn't a power of 2 breaks the gray pointers, so it has to fail elaboration
if verilator --lint-only -GDEPTH=12 rtl/async_fifo.sv > /dev/null 2>&1; then
    echo "async_fifo accepted DEPTH=12"
    exit 1
fi

echo "(!) Lint clean"
