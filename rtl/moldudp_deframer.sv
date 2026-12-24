/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// takes the MoldUDP64 header off each packet and passes on the ITCH msgs inside, every sequence number exactly once
// - repeats get dropped, gaps get counted
// - packets from another session get dropped, since their numbers have nothing to do with ours
// - if a packet's framing breaks, the rest of it gets dropped and the next packet starts clean
module moldudp_deframer
    import msg_pkg::*;
(
    input logic clk,
    input logic rst_n,
    input logic restart, // 1 cycle pulse from software: forget the session, the next whole packet picks the new one

    // axi4-stream slave
    input logic[7:0] s_axis_tdata, // raw packet bytes
    input logic s_axis_tvalid,
    input logic s_axis_tlast, // final byte of 1 UDP packet
    input logic[31:0] s_axis_tuser, // core cycle this byte arrived
    output logic s_axis_tready,

    // axi4-stream master
    output logic[7:0] m_axis_tdata, // bare ITCH bytes to send to parser
    output logic m_axis_tvalid,
    output logic m_axis_tlast, // last byte of 1 ITCH msg (or of a msg a short packet cut off)
    output logic[63:0] m_axis_tuser, // {cycle this byte's packet started, cycle this byte arrived}
    input logic m_axis_tready,

    // status
    output logic[63:0] sequence_num, // spec field is 8 bytes
    output logic gap_detected, // 1 cycle pulse
    output logic[31:0] gap_count, // total msgs missed
    output logic[31:0] packet_count, // total packets seen
    output logic packet_error,
    output logic frame_error, // 1 cycle pulse: this packet broke its own framing, so msgs may be lost with no gap to show it
    output logic session_error, // 1 cycle pulse: dropped a packet from another session
    output logic[31:0] dup_count // packets dropped because every msg in them was already applied
);
    
    typedef enum logic[2:0]{
        READ_SESSION = 3'd0, // 10 header bytes; has to match the first packet's
        READ_SEQUENCE = 3'd1, // 8 bytes; sequence_num
        READ_COUNT = 3'd2, // 2 bytes; msg_count - gap check here
        READ_LEN = 3'd3, // 2 bytes; curr_msg_len
        PASS_DATA = 3'd4, // push bytes (curr_msg_len many) to parser
        DROP = 3'd5 // rest of a packet we can't use (a repeat, or its framing broke): eat bytes until its tlast
    } state_enum;
    state_enum state;

    logic[3:0] byte_count; // pos in current field
    logic[15:0] msg_count; // msgs left in this packet
    logic[15:0] curr_msg_len; // bytes left in curr msg
    logic[63:0] expected_sequence; // seq of the next msg we need
    logic first_packet; // nothing to compare the first packet to

    // sequence numbers only mean something inside 1 session. a new one can count from 1 again
    logic[9:0][7:0] session; // the first packet's
    logic session_differs; // some byte of this packet's didn't match

    // after this cycle we're between packets, not partway through one
    logic between_packets;
    assign between_packets = (s_axis_tvalid && s_axis_tready) ? s_axis_tlast : (state == READ_SESSION && byte_count == 4'd0);

    // msgs at the front of this packet that we already have
    logic[15:0] skip_msgs;

    // full count on the field's last byte (0 = heartbeat, 0xFFFF = end of session, neither has msgs behind it)
    logic[15:0] count_now;
    logic header_only;
    assign count_now = {msg_count[7:0], s_axis_tdata};
    assign header_only = (count_now == 16'd0) || (count_now == 16'hFFFF);

    // behind = a repeat (UDP can send one twice, and an A/B pair always does). only what's past expected is new
    logic[63:0] packet_end; // seq of the msg after this packet's last one
    logic behind;
    assign packet_end = sequence_num + (header_only ? 64'd0 : {48'd0, count_now});
    assign behind = !first_packet && (sequence_num < expected_sequence);

    logic[31:0] packet_start_cycle;

    // full length on the field's last byte
    logic[15:0] len_now;
    assign len_now = {curr_msg_len[7:0], s_axis_tdata};

    // a new byte can come in the same cycle the parser takes the held one, so 1 byte per cycle
    assign s_axis_tready = !m_axis_tvalid || m_axis_tready;

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            state <= READ_SESSION;
            byte_count <= '0;
            gap_detected <= '0;
            gap_count <= '0;
            packet_count <= '0;
            first_packet <= 1'b1;
            m_axis_tvalid <= '0;
            packet_error <= '0;
            frame_error <= '0;
            dup_count <= '0;
            skip_msgs <= '0;
            session_error <= '0;
        end
        else begin
            gap_detected <= 1'b0;
            frame_error <= 1'b0;
            session_error <= 1'b0;

            if (m_axis_tready) begin
                m_axis_tvalid <= 1'b0; // only once it's taken
            end

            if (s_axis_tvalid && s_axis_tready) begin
                case (state)
                    // header field 1: session 10 bytes
                    READ_SESSION: begin
                        if (byte_count == 4'd0) begin
                            packet_start_cycle <= s_axis_tuser;
                        end
                        if (first_packet) begin
                            session[byte_count] <= s_axis_tdata;
                        end
                        // byte 0 starts the compare over
                        session_differs <= (byte_count != 4'd0 && session_differs) || (s_axis_tdata != session[byte_count]);
                        if (s_axis_tlast) begin
                            // a packet can't end inside its header: drop it, the next byte starts a new one
                            packet_error <= 1'b1;
                            frame_error <= 1'b1;
                            byte_count <= 4'd0;
                        end
                        else if (byte_count == 4'd9) begin // bytes 0-9 = 10 = session len
                            byte_count <= 4'd0;
                            state <= READ_SEQUENCE;
                        end
                        else begin
                            byte_count <= byte_count + 4'd1;
                        end
                    end

                    // header field 2: sequence num 8 bytes
                    READ_SEQUENCE: begin
                        sequence_num <= {sequence_num[55:0], s_axis_tdata}; 
                        // big endian: shift up, new byte at the bottom
                        if (s_axis_tlast) begin
                            packet_error <= 1'b1;
                            frame_error <= 1'b1;
                            byte_count <= 4'd0;
                            state <= READ_SESSION;
                        end
                        else if (byte_count == 4'd7) begin // bytes 0-7 = 8 = seq len
                            byte_count <= 4'd0;
                            state <= READ_COUNT;
                        end
                        else begin
                            byte_count <= byte_count + 4'd1;
                        end
                    end

                    // header field 3: itch-message count 2 bytes
                    READ_COUNT: begin
                        msg_count <= {msg_count[7:0], s_axis_tdata};

                        if (byte_count == 4'd1) begin // bytes 0-1 = 2 = count len
                            byte_count <= 4'd0;
                            packet_count <= packet_count + 32'd1;
                            first_packet <= 1'b0;
                            skip_msgs <= '0;

                            if (!first_packet && session_differs) begin
                                session_error <= 1'b1;
                                state <= s_axis_tlast ? READ_SESSION : DROP;
                            end
                            else if (behind) begin
                                // already applied all of it (or it's an old heartbeat, which says nothing new)
                                if (header_only || packet_end <= expected_sequence) begin
                                    if (!header_only) begin
                                        dup_count <= dup_count + 32'd1;
                                    end
                                    state <= s_axis_tlast ? READ_SESSION : DROP;
                                end
                                // runs past expected: walk the msgs we have, pass the new ones
                                else begin
                                    skip_msgs <= 16'(expected_sequence - sequence_num);
                                    if (s_axis_tlast) begin
                                        packet_error <= 1'b1;
                                        frame_error <= 1'b1;
                                        state <= READ_SESSION;
                                    end
                                    else begin
                                        state <= READ_LEN;
                                    end
                                end
                            end
                            else begin
                                // GAP CHECK: this packet has to start at the next msg we need
                                if (!first_packet && sequence_num != expected_sequence) begin
                                    gap_detected <= 1'b1;
                                    gap_count <= gap_count + sequence_num[31:0] - expected_sequence[31:0];
                                end

                                // PASS_DATA moves this 1 msg at a time, so msgs a packet claims but never sends still show up as a gap
                                expected_sequence <= sequence_num;

                                if (header_only) begin
                                    if (!s_axis_tlast) begin
                                        packet_error <= 1'b1;
                                        frame_error <= 1'b1;
                                        state <= DROP;
                                    end
                                    else begin
                                        state <= READ_SESSION;
                                    end
                                end
                                // claims msgs but ended at its header
                                else if (s_axis_tlast) begin
                                    packet_error <= 1'b1;
                                    frame_error <= 1'b1;
                                    state <= READ_SESSION;
                                end
                                else begin
                                    state <= READ_LEN;
                                end
                            end
                        end
                        else if (s_axis_tlast) begin
                            packet_error <= 1'b1;
                            frame_error <= 1'b1;
                            byte_count <= 4'd0;
                            state <= READ_SESSION;
                        end
                        else begin
                            byte_count <= byte_count + 4'd1;
                        end
                    end

                    // each msg: length 2 bytes (big endian)
                    READ_LEN: begin
                        curr_msg_len <= {curr_msg_len[7:0], s_axis_tdata};

                        if (s_axis_tlast) begin
                            packet_error <= 1'b1;
                            frame_error <= 1'b1;
                            byte_count <= 4'd0;
                            state <= READ_SESSION;
                        end
                        else if (byte_count == 4'd1) begin
                            byte_count <= 4'd0;
                            // no ITCH msg is 0 bytes, so nothing after this in the packet lines up
                            if (len_now == 16'd0) begin
                                packet_error <= 1'b1;
                                frame_error <= 1'b1;
                                state <= DROP;
                            end
                            else begin
                                state <= PASS_DATA;
                            end
                        end
                        else begin
                            byte_count <= byte_count + 4'd1;
                        end
                    end

                    // each msg: curr_msg_len bytes of raw ITCH for the parser
                    PASS_DATA: begin
                        if (skip_msgs == 16'd0) begin
                            m_axis_tdata <= s_axis_tdata;
                            m_axis_tuser <= {packet_start_cycle, s_axis_tuser};
                            m_axis_tvalid <= 1'b1;
                            // a packet cut off mid msg still ends the msg, so the parser drops it instead of reading on
                            m_axis_tlast <= (curr_msg_len == 16'd1) || s_axis_tlast;
                        end

                        // last byte of this msg
                        if (curr_msg_len == 16'd1) begin
                            if (skip_msgs != 16'd0) begin
                                skip_msgs <= skip_msgs - 16'd1;
                            end
                            else begin
                                expected_sequence <= expected_sequence + 64'd1;
                            end
                            if (msg_count == 16'd1) begin // last msg in the packet
                                if (!s_axis_tlast) begin
                                    // extra bytes after the last msg
                                    packet_error <= 1'b1;
                                    frame_error <= 1'b1;
                                    state <= DROP;
                                end
                                else begin
                                    state <= READ_SESSION;
                                end
                            end
                            else begin
                                if (s_axis_tlast) begin
                                    packet_error <= 1'b1; // ended early, so msgs are missing
                                    frame_error <= 1'b1;
                                    state <= READ_SESSION;
                                end
                                else begin
                                    state <= READ_LEN;
                                end
                                msg_count <= msg_count - 16'd1;
                            end
                        end 
                        else if (s_axis_tlast) begin
                            packet_error <= 1'b1;
                            frame_error <= 1'b1;
                            state <= READ_SESSION;
                        end
                        else begin
                            curr_msg_len <= curr_msg_len - 16'd1;
                        end
                    end

                    DROP: begin
                        if (s_axis_tlast) begin
                            state <= READ_SESSION;
                        end
                    end

                    default: ;
                endcase
            end

            // last, so it beats whatever this byte was doing
            if (restart) begin
                first_packet <= 1'b1;
                m_axis_tvalid <= 1'b0;
                byte_count <= '0;
                state <= between_packets ? READ_SESSION : DROP;
            end
        end
    end

    `ifdef SIM
        assert property(
            @(posedge clk) disable iff (!rst_n)
            m_axis_tvalid |-> $past(state == PASS_DATA)
        ) else $error("used a byte outside PASS_DATA");
        assert property(
            @(posedge clk) disable iff (!rst_n || restart)
            (m_axis_tvalid && !m_axis_tready) |=> m_axis_tvalid
        ) else $error("AXI error (tvalid dropped before we accepted from prev cycle handshake)");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            gap_count >= $past(gap_count)
        ) else $error("gap_count decremented");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (state != READ_SESSION || byte_count <= 4'd9)
            && (state != READ_SEQUENCE || byte_count <= 4'd7)
            && (!(state == READ_COUNT || state == READ_LEN) || byte_count <= 4'd1)
            && (state != PASS_DATA || byte_count == 4'd0)
            && (state != DROP || byte_count == 4'd0)
        ) else $error("byte_count ran past its field");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (m_axis_tvalid && !m_axis_tready) |=> $stable(m_axis_tdata)
        ) else $error("AXI error (tdata changed while an offer was pending)");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (packet_count != $past(packet_count)) |-> ((packet_count == $past(packet_count) + 32'd1) && ($past(state) == READ_COUNT))
        ) else $error("packet_count moved by more than 1 or outside READ_COUNT");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            gap_detected |-> (($past(state) == READ_COUNT) && (gap_count != $past(gap_count)))
        ) else $error("gap pulse without a header or without gap_count moving");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (s_axis_tvalid && s_axis_tready && s_axis_tlast) |=> (state == READ_SESSION)
        ) else $error("a packet's tlast didn't resync to the next header");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            frame_error |-> packet_error
        ) else $error("framing error without packet_error");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            session_error |-> (state == DROP || state == READ_SESSION) && !gap_detected && $stable(expected_sequence)
        ) else $error("a packet from another session changed something");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            restart |=> (first_packet && !m_axis_tvalid && (state == READ_SESSION || state == DROP))
        ) else $error("restart left something from the old session");
        // backwards would let old msgs in again
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (!first_packet && !$past(first_packet)) |-> (expected_sequence >= $past(expected_sequence))
        ) else $error("expected seq went backwards");

        // counts seq nums on its own, so the skip logic gets checked against something separate
        logic[63:0] sva_msg_seq; // seq of the msg PASS_DATA is on
        logic[63:0] sva_last_passed;
        logic sva_passed_any;
        logic sva_passing_end; // last byte of a msg that goes to the parser
        assign sva_passing_end = s_axis_tvalid && s_axis_tready && (state == PASS_DATA) && (curr_msg_len == 16'd1) && (skip_msgs == 16'd0);
        always_ff @(posedge clk) begin
            if (!rst_n || restart) begin
                sva_passed_any <= '0;
            end
            else if (s_axis_tvalid && s_axis_tready) begin
                if (state == READ_COUNT && byte_count == 4'd1) begin
                    sva_msg_seq <= sequence_num;
                end
                else if (state == PASS_DATA && curr_msg_len == 16'd1) begin
                    sva_msg_seq <= sva_msg_seq + 64'd1;
                    if (skip_msgs == 16'd0) begin
                        sva_last_passed <= sva_msg_seq;
                        sva_passed_any <= 1'b1;
                    end
                end
            end
        end
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (sva_passing_end && sva_passed_any) |-> (sva_msg_seq > sva_last_passed)
        ) else $error("passed a msg whose seq was already applied");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            sva_passing_end |-> (sva_msg_seq == expected_sequence)
        ) else $error("passed a msg that isn't the next one expected");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            sva_passing_end |=> (expected_sequence == $past(expected_sequence) + 64'd1)
        ) else $error("a whole msg came in but expected didn't move past it");
    `endif

endmodule
