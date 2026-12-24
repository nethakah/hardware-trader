/*
rm -rf obj_dir
verilator --cc --exe --build -j 0  --assert +define+SIM --top-module moldudp_deframer rtl/msg_pkg.sv rtl/moldudp_deframer.sv tb/tb_moldudp_deframer.cpp
./obj_dir/Vmoldudp_deframer
*/

#include "Vmoldudp_deframer.h"
#include <verilated.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include "contracts.hpp"
#include "itch_messages.hpp"

static int failures = 0;
static constexpr int RESET_CYCLES = 5;

// m_axis_tlast of every byte that came out (same index as out[]), and frame_error pulses seen
static uint8_t out_last[8192];
static int frame_errors = 0;
static int cycles_run = 0;

static void check(uint64_t actual, uint64_t expected, const char *name){
    REQUIRES(name != nullptr);
    //

    if (actual != expected){
        std::printf("FAILED %-24s. got: 0x%llx; expected: 0x%llx\n",
                    name, (unsigned long long)actual, (unsigned long long)expected);
        failures++;
    }
}

static void tick(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    dut->clk = 0;
    dut->eval();
    dut->clk = 1;
    dut->eval();
}

static void reset (Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    dut->rst_n = 0;
    dut->s_axis_tvalid = 0;
    dut->s_axis_tdata = 0;
    dut->s_axis_tlast = 0;
    dut->m_axis_tready = 1;

    for (int i = 0; i < RESET_CYCLES; i++){
        tick(dut);
    }

    dut->rst_n = 1;
    tick(dut);
    frame_errors = 0;
    cycles_run = 0;

    //
    ENSURES(dut->rst_n == 1);
    ENSURES(dut->m_axis_tvalid == 0);
}

static void feed_byte(
    Vmoldudp_deframer *dut,
    uint8_t b,
    bool last,
    uint8_t *out,
    size_t *out_len,
    int max_wait = 100
){
    REQUIRES(dut != nullptr);
    REQUIRES(out != nullptr);
    REQUIRES(out_len != nullptr);
    REQUIRES(dut->rst_n == 1);

    dut->s_axis_tdata = b;
    dut->s_axis_tvalid = 1;
    dut->s_axis_tlast = last ? 1 : 0;

    for (int wait = 0; wait < max_wait; wait++){
        dut->eval();
        bool accepted = dut->s_axis_tready;
        if (dut->m_axis_tvalid && dut->m_axis_tready){
            out_last[*out_len] = dut->m_axis_tlast;
            out[*out_len] = dut->m_axis_tdata;
            (*out_len)++;
        }
        
        tick(dut);
        cycles_run++;
        frame_errors += dut->frame_error;
        if (accepted){
            return;
        }
    }

    std::printf("FAILED: byte stalled >%d cycles\n", max_wait);
    failures++;
}

static void drain(
    Vmoldudp_deframer *dut,
    uint8_t *out,
    size_t *out_len, 
    int cycles = 10
){
    REQUIRES(dut != nullptr);
    REQUIRES(out != nullptr);
    REQUIRES(out_len != nullptr);
    //

    dut->s_axis_tvalid = 0;

    for (int i = 0; i < cycles; i++){
        dut->eval();
        if (dut->m_axis_tvalid && dut->m_axis_tready){
            out_last[*out_len] = dut->m_axis_tlast;
            out[*out_len] = dut->m_axis_tdata;
            (*out_len)++;
        }
        tick(dut);
        frame_errors += dut->frame_error;
    }
}

static void test_single_packet(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: single packet; 2 msgs\n");
    reset(dut);

    OrderAdd add;
    add.stock_locate = 1;
    add.tracking_num = 1;
    add.timestamp = 1000;
    add.order_ref_num = 100;
    add.is_buy = true;
    add.shares = 500;
    add.stock = "AAPL";
    add.price = 1500000;

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 2;
    del.timestamp = 2000;
    del.order_ref_num = 100;

    uint8_t itch_a[ORDER_ADD_LEN];
    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_add(itch_a, add);
    build_order_delete(itch_d, del);

    // 20 header + 2+36 + 2+19 = 79 bytes
    uint8_t packet[128];
    size_t n = 0;
    build_mold_header(&packet[0], 1000, 2); // seq 1000; 2 msgs
    n = MOLD_HEADER_LEN;
    n += build_mold_msg(&packet[n], itch_a, ORDER_ADD_LEN);
    n += build_mold_msg(&packet[n], itch_d, ORDER_DELETE_LEN);

    uint8_t out[128]; // so we have enough room >79
    size_t out_len = 0;

    // feed bytes of packet and asssert tlast on final byte
    for (size_t i = 0; i < n; i++){
        feed_byte(dut, packet[i], i==n-1, out, &out_len);
    }
    drain(dut, out, &out_len);

    // check1: itch bytes came out (not more not less)
    check(out_len, ORDER_ADD_LEN+ORDER_DELETE_LEN, "output length");
    if (out_len != ORDER_ADD_LEN+ORDER_DELETE_LEN){
        return;
    }

    // check2: bytes are identical to built ones
    check(std::memcmp(out, itch_a, ORDER_ADD_LEN) == 0, 1, "msg 0 bytes match");
    check(std::memcmp(out+ORDER_ADD_LEN, itch_d, ORDER_DELETE_LEN) == 0, 1, "msg 1 bytes match");

    // check3: status outputs
    check(dut->sequence_num, 1000, "sequence_num");
    check(dut->packet_count, 1, "packet_count");
    check(dut->gap_count, 0, "gap_count");
}

static void test_gap_detect(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: sequence gap detection\n");
    reset(dut);

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 100;

    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_delete(itch_d, del);

    uint8_t out[256]; // 4 msgs * 19 bytes = 76
    size_t out_len = 0;

    // gap is the jump of 3 past the expected 1002 after 1000
    uint64_t sequences[2] = {1000, 1005};

    for (int p = 0; p < 2; p++){
        uint8_t packet[128];
        size_t n = 0;
        build_mold_header(&packet[0], sequences[p], 2); // 2 msgs/pkt

        n = MOLD_HEADER_LEN;
        n += build_mold_msg(&packet[n], itch_d, ORDER_DELETE_LEN);
        n += build_mold_msg(&packet[n], itch_d, ORDER_DELETE_LEN);

        for (size_t i = 0; i < n; i++){
            feed_byte(dut, packet[i], i==n-1, out, &out_len);
        }
    }

    drain(dut, out, &out_len);
    check(dut->packet_count, 2, "packet_count");
    check(dut->gap_count, 3, "gap_count (1005-1002)"); // notice 3 msgs missing
    check(out_len, ORDER_DELETE_LEN*4, "all 4 received msgs passed"); // the non-missed ones passed cleanly

}

// feeds 1 whole packet (header + msgs), tlast on its final byte
static void feed_packet(Vmoldudp_deframer *dut, uint64_t sequence, uint16_t msg_count, const uint8_t *itch, uint16_t len, int msgs,
    uint8_t *out, size_t *out_len){
    REQUIRES(dut != nullptr);
    REQUIRES(msgs >= 0 && msgs <= 4);
    //

    uint8_t packet[256];
    build_mold_header(&packet[0], sequence, msg_count);
    size_t n = MOLD_HEADER_LEN;
    for (int m = 0; m < msgs; m++){
        n += build_mold_msg(&packet[n], itch, len);
    }
    for (size_t i = 0; i < n; i++){
        feed_byte(dut, packet[i], i == n-1, out, out_len);
    }
}

// MoldUDP64 sends a header-only packet (count 0) every second the feed is quiet, its seq = the next msg's seq
static void test_heartbeat(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: heartbeat (count 0) between data packets\n");
    reset(dut);

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 100;
    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_delete(itch_d, del);

    uint8_t out[8192];
    size_t out_len = 0;
    feed_packet(dut, 1000, 2, itch_d, ORDER_DELETE_LEN, 2, out, &out_len);
    feed_packet(dut, 1002, 0, itch_d, ORDER_DELETE_LEN, 0, out, &out_len); // heartbeat
    feed_packet(dut, 1002, 1, itch_d, ORDER_DELETE_LEN, 1, out, &out_len);
    drain(dut, out, &out_len);

    check(out_len, ORDER_DELETE_LEN*3, "only the 3 real msgs come out");
    check(dut->gap_count, 0, "no gap");
    check(dut->packet_error, 0, "no packet_error");
    check(dut->packet_count, 3, "packet_count");
    if (out_len == ORDER_DELETE_LEN*3){
        check(std::memcmp(out + ORDER_DELETE_LEN*2, itch_d, ORDER_DELETE_LEN) == 0, 1, "msg after heartbeat intact");
    }
}

// a heartbeat can be the first thing that shows a gap (its seq jumped)
static void test_heartbeat_gap(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: heartbeat that shows a gap\n");
    reset(dut);

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 100;
    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_delete(itch_d, del);

    uint8_t out[8192];
    size_t out_len = 0;
    feed_packet(dut, 1000, 2, itch_d, ORDER_DELETE_LEN, 2, out, &out_len);
    feed_packet(dut, 1005, 0, itch_d, ORDER_DELETE_LEN, 0, out, &out_len); // 1002-1004 lost
    feed_packet(dut, 1005, 1, itch_d, ORDER_DELETE_LEN, 1, out, &out_len);
    drain(dut, out, &out_len);

    check(dut->gap_count, 3, "gap_count (1005-1002), counted once");
    check(out_len, ORDER_DELETE_LEN*3, "the 3 real msgs come out");
    check(dut->packet_error, 0, "no packet_error");
}

// count 0xFFFF = end of session: header only, and it must not push expected seq 65535 ahead
static void test_end_of_session(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: end of session (count 0xFFFF)\n");
    reset(dut);

    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 100;
    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_delete(itch_d, del);

    uint8_t out[8192];
    size_t out_len = 0;
    feed_packet(dut, 1000, 1, itch_d, ORDER_DELETE_LEN, 1, out, &out_len);
    feed_packet(dut, 1001, 0xFFFF, itch_d, ORDER_DELETE_LEN, 0, out, &out_len);
    feed_packet(dut, 1001, 1, itch_d, ORDER_DELETE_LEN, 1, out, &out_len); // a late repeat of the same seq is still in order
    drain(dut, out, &out_len);

    check(out_len, ORDER_DELETE_LEN*2, "only the 2 real msgs come out");
    check(dut->gap_count, 0, "no gap");
    check(dut->packet_error, 0, "no packet_error");
}

// a data packet whose tlast lands on the count bytes ended before its msgs
static void test_truncated_after_header(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: packet that says 2 msgs but ends after the header\n");
    reset(dut);

    uint8_t out[8192];
    size_t out_len = 0;
    uint8_t packet[MOLD_HEADER_LEN];
    build_mold_header(&packet[0], 1000, 2);
    for (size_t i = 0; i < MOLD_HEADER_LEN; i++){
        feed_byte(dut, packet[i], i == MOLD_HEADER_LEN-1, out, &out_len);
    }
    drain(dut, out, &out_len);
    check(dut->packet_error, 1, "packet_error");

    // and the next good packet still frames right
    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 100;
    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_delete(itch_d, del);
    feed_packet(dut, 1002, 1, itch_d, ORDER_DELETE_LEN, 1, out, &out_len);
    drain(dut, out, &out_len);
    check(out_len, ORDER_DELETE_LEN, "next packet's msg comes out");
    if (out_len == ORDER_DELETE_LEN){
        check(std::memcmp(out, itch_d, ORDER_DELETE_LEN) == 0, 1, "next packet's msg intact");
    }
}

// a heartbeat with bytes after its header is malformed
static void test_heartbeat_with_extra(Vmoldudp_deframer *dut){
    REQUIRES(dut != nullptr);
    //

    std::printf("TESTING: heartbeat with bytes after the header\n");
    reset(dut);

    uint8_t out[8192];
    size_t out_len = 0;
    uint8_t packet[MOLD_HEADER_LEN + 3];
    build_mold_header(&packet[0], 1000, 0);
    packet[MOLD_HEADER_LEN] = 0;
    packet[MOLD_HEADER_LEN + 1] = 1;
    packet[MOLD_HEADER_LEN + 2] = 'D';
    for (size_t i = 0; i < sizeof(packet); i++){
        feed_byte(dut, packet[i], i == sizeof(packet)-1, out, &out_len);
    }
    drain(dut, out, &out_len);
    check(dut->packet_error, 1, "packet_error");
    check(frame_errors, 1, "frame_error pulse");

    // the 3 extra bytes can't be read as the next header
    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = 100;
    uint8_t itch_d[ORDER_DELETE_LEN];
    build_order_delete(itch_d, del);
    feed_packet(dut, 1000, 1, itch_d, ORDER_DELETE_LEN, 1, out, &out_len);
    drain(dut, out, &out_len);
    check(out_len, ORDER_DELETE_LEN, "next packet's msg comes out");
}

// 4 different D's (refs 100-103), so it's clear which msgs came out
static void build_d(uint8_t *dest, uint64_t ref){
    OrderDelete del;
    del.stock_locate = 1;
    del.tracking_num = 1;
    del.timestamp = 1000;
    del.order_ref_num = ref;
    build_order_delete(dest, del);
}

// packet of D's with the given refs, tlast on its last byte unless cut_at says to end early
static size_t build_d_packet(uint8_t *packet, uint64_t sequence, uint16_t msg_count, const uint64_t *refs, int msgs){
    build_mold_header(&packet[0], sequence, msg_count);
    size_t n = MOLD_HEADER_LEN;
    for (int m = 0; m < msgs; m++){
        uint8_t d[ORDER_DELETE_LEN];
        build_d(d, refs[m]);
        n += build_mold_msg(&packet[n], d, ORDER_DELETE_LEN);
    }
    return n;
}

static void feed_bytes(Vmoldudp_deframer *dut, const uint8_t *p, size_t n, uint8_t *out, size_t *out_len){
    for (size_t i = 0; i < n; i++){
        feed_byte(dut, p[i], i == n-1, out, out_len);
    }
}

// the ref of the k-th D in out (refs sit at offset 11 of each 19B msg)
static uint64_t out_ref(const uint8_t *out, int k){
    uint64_t r = 0;
    for (int i = 0; i < 8; i++){
        r = (r << 8) | out[k*ORDER_DELETE_LEN + 11 + i];
    }
    return r;
}

// UDP can deliver a packet twice, and with A/B feeds every packet shows up twice on purpose
// a repeat has to be dropped, not counted as a gap or applied again
static void test_duplicate_packet(Vmoldudp_deframer *dut){
    std::printf("TESTING: a repeated packet is dropped (not a gap, not applied twice)\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0, n;
    uint64_t refs[2] = {100, 101};
    n = build_d_packet(p, 1000, 2, refs, 2);
    feed_bytes(dut, p, n, out, &out_len);
    feed_bytes(dut, p, n, out, &out_len); // the exact same packet again
    uint64_t r3[1] = {102};
    n = build_d_packet(p, 1002, 1, r3, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(out_len, ORDER_DELETE_LEN*3, "3 msgs out, the repeat's 2 aren't");
    check(dut->dup_count, 1, "dup_count");
    check(dut->gap_count, 0, "no gap");
    check(dut->packet_count, 3, "all 3 packets counted");
    check(frame_errors, 0, "a repeat isn't a framing error");
    if (out_len == ORDER_DELETE_LEN*3){
        check(out_ref(out, 2), 102, "the msg after the repeat is the new one");
    }
}

// an older packet showing up late (reordered) gets dropped too
static void test_old_packet_late(Vmoldudp_deframer *dut){
    std::printf("TESTING: an older packet arriving late is dropped\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0, n;
    uint64_t a[1] = {100}, b[1] = {101};
    n = build_d_packet(p, 1000, 1, a, 1);
    feed_bytes(dut, p, n, out, &out_len);
    n = build_d_packet(p, 1001, 1, b, 1);
    feed_bytes(dut, p, n, out, &out_len);
    n = build_d_packet(p, 1000, 1, a, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(out_len, ORDER_DELETE_LEN*2, "only 2 msgs out");
    check(dut->dup_count, 1, "dup_count");
    check(dut->gap_count, 0, "no gap");
}

// a packet that starts before expected but runs past it: skip what we have, keep the rest
static void test_partial_overlap(Vmoldudp_deframer *dut){
    std::printf("TESTING: a packet that overlaps what we've seen only passes the new msgs\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0, n;
    uint64_t first[2] = {100, 101};
    n = build_d_packet(p, 1000, 2, first, 2);
    feed_bytes(dut, p, n, out, &out_len);
    uint64_t second[3] = {101, 102, 103}; // seq 1001-1003, 1001 already applied
    n = build_d_packet(p, 1001, 3, second, 3);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(out_len, ORDER_DELETE_LEN*4, "4 msgs out, 101 only once");
    if (out_len == ORDER_DELETE_LEN*4){
        for (int k = 0; k < 4; k++){
            check(out_ref(out, k), 100 + k, "msgs in order, each once");
        }
    }
    check(dut->dup_count, 0, "not a full repeat");
    check(dut->gap_count, 0, "no gap");

    // and the expected seq moved to 1004
    uint64_t next[1] = {104};
    n = build_d_packet(p, 1004, 1, next, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);
    check(dut->gap_count, 0, "1004 is next, no gap");
}

// a heartbeat that's behind (reordered) says nothing new
static void test_stale_heartbeat(Vmoldudp_deframer *dut){
    std::printf("TESTING: an old heartbeat isn't a gap\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0, n;
    uint64_t r[2] = {100, 101};
    n = build_d_packet(p, 1000, 2, r, 2);
    feed_bytes(dut, p, n, out, &out_len);
    n = build_d_packet(p, 1001, 0, r, 0); // heartbeat says 1001, we're already at 1002
    feed_bytes(dut, p, n, out, &out_len);
    uint64_t r2[1] = {102};
    n = build_d_packet(p, 1002, 1, r2, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(dut->gap_count, 0, "no gap");
    check(dut->gap_detected, 0, "no gap pulse");
    check(out_len, ORDER_DELETE_LEN*3, "3 msgs out");
}

// a msg length of 0 can't be right, and nothing after it in the packet can be trusted
static void test_len_zero(Vmoldudp_deframer *dut){
    std::printf("TESTING: msg length 0 drops the rest of the packet, the next one is fine\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0;
    build_mold_header(&p[0], 1000, 2);
    size_t n = MOLD_HEADER_LEN;
    p[n++] = 0;
    p[n++] = 0; // length 0
    uint8_t d[ORDER_DELETE_LEN];
    build_d(d, 100);
    n += build_mold_msg(&p[n], d, ORDER_DELETE_LEN);
    feed_bytes(dut, p, n, out, &out_len);

    uint64_t r[1] = {101};
    n = build_d_packet(p, 1002, 1, r, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(dut->packet_error, 1, "packet_error");
    check(frame_errors, 1, "frame_error pulse");
    check(out_len, ORDER_DELETE_LEN, "only the next packet's msg");
    if (out_len == ORDER_DELETE_LEN){
        check(out_ref(out, 0), 101, "and it's intact");
    }
}

// a packet cut off in the middle of a msg: the parser gets tlast early (so it drops the msg) and the next packet frames
static void test_truncated_mid_msg(Vmoldudp_deframer *dut){
    std::printf("TESTING: packet cut off mid msg ends that msg with tlast, next packet is fine\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0;
    uint64_t r[1] = {100};
    size_t full = build_d_packet(p, 1000, 1, r, 1);
    size_t cut = MOLD_HEADER_LEN + 2 + 10; // header, length, 10 of the D's 19 bytes
    (void)full;
    feed_bytes(dut, p, cut, out, &out_len);
    drain(dut, out, &out_len);
    check(out_len, 10, "the 10 bytes that came in");
    check(out_len >= 10 && out_last[9], 1, "tlast on the last one");
    check(frame_errors, 1, "frame_error pulse");

    out_len = 0;
    uint64_t r2[1] = {101};
    size_t n = build_d_packet(p, 1001, 1, r2, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);
    check(out_len, ORDER_DELETE_LEN, "next packet's msg");
    if (out_len == ORDER_DELETE_LEN){
        check(out_ref(out, 0), 101, "intact");
    }
}

// bytes after a packet's last msg aren't a header
static void test_extra_after_last_msg(Vmoldudp_deframer *dut){
    std::printf("TESTING: bytes after the last msg are dropped, next packet is fine\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0;
    uint64_t r[1] = {100};
    size_t n = build_d_packet(p, 1000, 1, r, 1);
    for (int i = 0; i < 5; i++){
        p[n++] = 'S';
    }
    feed_bytes(dut, p, n, out, &out_len);
    uint64_t r2[1] = {101};
    n = build_d_packet(p, 1001, 1, r2, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(frame_errors, 1, "frame_error pulse");
    check(out_len, ORDER_DELETE_LEN*2, "both msgs");
    if (out_len == ORDER_DELETE_LEN*2){
        check(out_ref(out, 1), 101, "second packet's msg intact");
    }
}

// tlast in the middle of the header
static void test_short_header(Vmoldudp_deframer *dut){
    std::printf("TESTING: packet that ends inside the header, next packet is fine\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0;
    uint64_t r[1] = {100};
    build_d_packet(p, 1000, 1, r, 1);
    feed_bytes(dut, p, 15, out, &out_len); // ends in the seq field
    size_t n = build_d_packet(p, 1000, 1, r, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(frame_errors, 1, "frame_error pulse");
    check(out_len, ORDER_DELETE_LEN, "next packet's msg");
    check(dut->packet_count, 1, "only 1 full header");
}

// the parser resyncs on every msg boundary, so it needs tlast on each msg's last byte
static void test_msg_tlast(Vmoldudp_deframer *dut){
    std::printf("TESTING: tlast on the last byte of every msg\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0;
    uint64_t r[3] = {100, 101, 102};
    size_t n = build_d_packet(p, 1000, 3, r, 3);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);

    check(out_len, ORDER_DELETE_LEN*3, "3 msgs");
    int lasts = 0, wrong = 0;
    for (size_t i = 0; i < out_len; i++){
        bool should = ((i + 1) % ORDER_DELETE_LEN) == 0;
        lasts += out_last[i];
        wrong += (out_last[i] != should);
    }
    check(lasts, 3, "3 tlasts");
    check(wrong, 0, "each on a msg's last byte");
}

// 1 byte per cycle: a 200B msg shouldn't take 400 cycles
static void test_full_rate(Vmoldudp_deframer *dut){
    std::printf("TESTING: 1 payload byte per cycle\n");
    reset(dut);

    uint8_t out[8192], p[256];
    size_t out_len = 0;
    build_mold_header(&p[0], 1000, 1);
    size_t n = MOLD_HEADER_LEN;
    uint8_t msg[200];
    for (int i = 0; i < 200; i++){
        msg[i] = (uint8_t)i;
    }
    n += build_mold_msg(&p[n], msg, 200);
    feed_bytes(dut, p, n, out, &out_len);
    check(cycles_run, (int)n, "every byte in on its own cycle, no stalls");
}

// expected only moves past a msg that really came in, so what a cut packet lost still counts as lost
static void test_truncated_counts_as_missing(){
    std::printf("TESTING: msgs a cut packet lost show up as a gap, and the other feed's copy fills them in\n");
    uint8_t out[8192], p[256];
    uint64_t refs[3] = {100, 101, 102};
    uint64_t next[1] = {103};
    size_t one_msg = 2 + ORDER_DELETE_LEN;

    // the next packet shows the gap
    Vmoldudp_deframer *dut = new Vmoldudp_deframer;
    reset(dut);
    size_t out_len = 0;
    size_t n = build_d_packet(p, 1000, 3, refs, 3);
    feed_bytes(dut, p, n - one_msg - 5, out, &out_len); // 100 whole, 101 cut, 102 never came
    check(frame_errors, 1, "frame_error pulse");
    n = build_d_packet(p, 1003, 1, next, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);
    check(dut->gap_count, 2, "101 and 102 are missing");
    dut->final();
    delete dut;

    // or the same packet comes again whole (the B feed)
    dut = new Vmoldudp_deframer;
    reset(dut);
    out_len = 0;
    n = build_d_packet(p, 1000, 3, refs, 3);
    feed_bytes(dut, p, n - 2*one_msg, out, &out_len); // only 100
    feed_bytes(dut, p, n, out, &out_len);
    n = build_d_packet(p, 1003, 1, next, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);
    check(out_len, ORDER_DELETE_LEN*4, "100-103 each came out once");
    if (out_len == ORDER_DELETE_LEN*4){
        for (int k = 0; k < 4; k++){
            check(out_ref(out, k), 100 + k, "in order");
        }
    }
    check(dut->gap_count, 0, "nothing missing after the copy");
    dut->final();
    delete dut;

    // a header with a bad count (says 5000) can't make every later packet look like a repeat
    dut = new Vmoldudp_deframer;
    reset(dut);
    out_len = 0;
    n = build_d_packet(p, 1000, 5000, refs, 1);
    feed_bytes(dut, p, n, out, &out_len);
    uint64_t r2[1] = {101};
    n = build_d_packet(p, 1001, 1, r2, 1);
    feed_bytes(dut, p, n, out, &out_len);
    drain(dut, out, &out_len);
    check(out_len, ORDER_DELETE_LEN*2, "the next packet still goes through");
    check(dut->dup_count, 0, "and isn't dropped as a repeat");
    dut->final();
    delete dut;
}

// sequence numbers only mean something inside 1 session
static void test_other_session(){
    std::printf("TESTING: packets from another session get dropped, whichever byte of it is different\n");
    uint8_t out[8192], p[256];
    for (int byte = 0; byte < 10; byte++){
        Vmoldudp_deframer *dut = new Vmoldudp_deframer;
        reset(dut);
        size_t out_len = 0;
        uint64_t ref = 100;
        int errors = 0;
        // ours, theirs (the next number we need), theirs again as a heartbeat, ours
        for (int k = 0; k < 4; k++){
            bool theirs = k == 1 || k == 2;
            int msgs = k == 2 ? 0 : 1;
            size_t n = build_d_packet(p, k == 0 ? 7 : 8, msgs, &ref, msgs);
            if (theirs){
                p[byte] ^= 0x01;
            }
            for (size_t i = 0; i < n; i++){
                feed_byte(dut, p[i], i == n - 1, out, &out_len);
                errors += dut->session_error;
            }
            ref++;
        }
        drain(dut, out, &out_len);
        check(errors, 2, "1 session_error for each of theirs");
        check(out_len, 2*ORDER_DELETE_LEN, "only ours came out");
        check(out_ref(out, 0), 100, "the first");
        check(out_ref(out, 1), 103, "and the next one, not theirs");
        check(dut->gap_count, 0, "no gap");
        check(dut->dup_count, 0, "not a repeat");
        check(frame_errors, 0, "nothing wrong with the framing");
        dut->final();
        delete dut;
    }
}

// restart can land on any byte of an old packet, with the parser taking bytes or not
static void test_restart_anywhere(){
    std::printf("TESTING: after a restart nothing from the old session comes out\n");
    uint8_t old_packet[256], new_packet[256];
    uint64_t old_refs[2] = {100, 101};
    uint64_t new_refs[2] = {500, 501};
    size_t old_len = build_d_packet(old_packet, 9000, 2, old_refs, 2);
    size_t new_len = build_d_packet(new_packet, 1, 2, new_refs, 2);
    std::memset(new_packet, 'T', 10);
    for (int stalled = 0; stalled < 2; stalled++){
        for (size_t at = 0; at <= old_len; at++){ // at = old_len: between the 2 packets
            Vmoldudp_deframer *dut = new Vmoldudp_deframer;
            reset(dut);
            uint8_t out[8192];
            size_t out_len = 0;
            for (size_t i = 0; i < old_len; i++){
                if (i == at){
                    dut->restart = 1; // for the cycle this byte goes in
                    dut->m_axis_tready = !stalled;
                    dut->s_axis_tdata = old_packet[i];
                    dut->s_axis_tlast = i == old_len - 1;
                    dut->s_axis_tvalid = 1;
                    dut->eval();
                    bool taken = dut->s_axis_tready;
                    tick(dut);
                    dut->restart = 0;
                    dut->m_axis_tready = 1;
                    out_len = 0; // only what comes out from here on counts
                    if (taken){
                        continue;
                    }
                }
                feed_byte(dut, old_packet[i], i == old_len - 1, out, &out_len);
            }
            if (at == old_len){
                drain(dut, out, &out_len);
                dut->restart = 1;
                tick(dut);
                dut->restart = 0;
                out_len = 0;
            }
            // when the byte with the restart was the packet's last one and didn't get taken, that byte is all that's left of the packet
            feed_bytes(dut, new_packet, new_len, out, &out_len);
            drain(dut, out, &out_len);
            check(out_len, 2*ORDER_DELETE_LEN, "only the new session's 2 msgs");
            check(out_ref(out, 0), 500, "its first");
            check(out_ref(out, 1), 501, "its second");
            check(dut->gap_count, 0, "going from 9000 to 1 isn't a gap");
            dut->final();
            delete dut;
        }
    }
}

int main(int argc, char **argv){
    Verilated::commandArgs(argc, argv);
    Vmoldudp_deframer *dut = new Vmoldudp_deframer;

    test_single_packet(dut);
    test_gap_detect(dut);
    test_heartbeat(dut);
    test_heartbeat_gap(dut);
    test_end_of_session(dut);
    test_truncated_after_header(dut);
    test_heartbeat_with_extra(dut);
    test_duplicate_packet(dut);
    test_old_packet_late(dut);
    test_partial_overlap(dut);
    test_stale_heartbeat(dut);
    test_len_zero(dut);
    test_truncated_mid_msg(dut);
    test_extra_after_last_msg(dut);
    test_short_header(dut);
    test_msg_tlast(dut);
    test_full_rate(dut);
    test_truncated_counts_as_missing();
    test_other_session();
    test_restart_anywhere();

    std::printf("\n%s (Failures: %d)\n",
                failures ? "FAILED" : "PASSED", failures);
    
    dut->final(); // tells Verilator simulation is over
    delete dut; // free()

    return failures ? 1 : 0;
}