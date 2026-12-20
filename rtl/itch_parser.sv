/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

module itch_parser 
    import msg_pkg::*;
(
    input logic clk,
    input logic rst_n, // active LO

    // Slave - raw ITCH byte stream in
    // transfer only on tvalid && tready
    input logic[7:0] s_axis_tdata, // 1 ITCH byte
    input logic       s_axis_tvalid, // upstream (MoldUDP64 deframer or tb): validate byte is real
    input logic       s_axis_tlast, // last byte of 1 msg, from MoldUDP's length field
    input logic[63:0] s_axis_tuser, // {packet start cycle, byte arrival cycle}, from the deframer
    output logic      s_axis_tready, // us: always 1 for now (we can always accept 1 byte)

    // Master - parsed msg out
    output msg_t      m_axis_tdata, // 480b packed msg
    output logic      m_axis_tvalid, // us: bundle is valid
    input logic       m_axis_tready, // downstream (orderbook): it can accept stuff

    output logic msg_error, // 1 cycle pulse: a msg whose type or length didn't match its boundary got dropped
    output logic[31:0] msg_error_count
);
    typedef enum logic[1:0]{
        READ_TYPE = 2'd0, // incoming byte is msg type code (offset 0)
        READ_BODY = 2'd1, // incoming byte is a field byte of curr msg
        SKIP_MSG = 2'd2 // a msg that can't be trusted (unknown type, or wrong length): eat it to its tlast
    } state_enum;

    state_enum state;
    logic[5:0] byte_index; // offset of current byte arriving
    logic[5:0] curr_len; // len of msg being consumed

    msg_t fsm_tdata; // FSM's output (feeds skid buffer (slave))
    logic fsm_tvalid;
    logic fsm_tready; // skid buffer telling FSM whether it can accept

    // dont accept bytes when we're holding output which the skid buffer cannot take
    // skid fills --> parser stops consuming --> FIFO fills --> DMA pauses = lossless
    // a new byte can come in the same cycle the skid buffer takes the finished msg, so no bubble between msgs
    assign s_axis_tready = !fsm_tvalid || fsm_tready;

    // padding added for testbench C++ extraction from bits easier
    assign fsm_tdata.rsvd0 = '0;
    assign fsm_tdata.rsvd1 = '0;
    assign fsm_tdata.rsvd2 = '0;
    assign fsm_tdata.rsvd3 = '0;

    // THE FSM (read bytes and fill-in fields) //
    always_ff @(posedge clk) begin
        if (!rst_n) begin
            state <= READ_TYPE;
            byte_index <= '0;
            fsm_tvalid <= '0;
            msg_error <= '0;
            msg_error_count <= '0;
        end else begin
            msg_error <= '0;

            if (fsm_tvalid && fsm_tready) begin
                fsm_tvalid <= '0;
            end

            // only transfer when tvalid && tready
            if (s_axis_tvalid && s_axis_tready) begin
                case (state)
                    READ_TYPE: begin
                        // every ITCH 5.0 type has a length, so we walk the body of ALL of them
                        // (decode_type gives MSG_NONE for the ones the book doesn't use, so they get dropped at the end)
                        // not an ITCH type, or a msg that ends on its type byte: drop the whole msg at its tlast
                        // (resyncing at the boundary means a body byte can never get read as a type)
                        if (msg_length(s_axis_tdata) == 6'd0 || s_axis_tlast) begin
                            msg_error <= 1'b1;
                            msg_error_count <= msg_error_count + 32'd1;
                            if (!s_axis_tlast) begin
                                state <= SKIP_MSG;
                            end
                        end
                        else begin
                            fsm_tdata.msg_type <= decode_type(s_axis_tdata);
                            curr_len <= msg_length(s_axis_tdata);
                            byte_index <= 6'd1;
                            state <= READ_BODY;
                        end
                    end

                    READ_BODY: begin
                        // identical for every message type (bytes 1-18)
                        case (byte_index)
                            // Stock locate @1 (2B)
                            6'd1: fsm_tdata.stock_locate[15:8] <= s_axis_tdata;
                            6'd2: fsm_tdata.stock_locate[7:0] <= s_axis_tdata;

                            // Tracking num @3 (2B)
                            6'd3: ;
                            6'd4: ;
                            
                            // Timestamp @5 (6B)
                            6'd5: fsm_tdata.timestamp[47:40] <= s_axis_tdata;
                            6'd6: fsm_tdata.timestamp[39:32] <= s_axis_tdata;
                            6'd7: fsm_tdata.timestamp[31:24] <= s_axis_tdata;
                            6'd8: fsm_tdata.timestamp[23:16] <= s_axis_tdata;
                            6'd9: fsm_tdata.timestamp[15:8] <= s_axis_tdata;
                            6'd10: fsm_tdata.timestamp[7:0] <= s_axis_tdata;

                            // Order ref num @11 (8B)
                            6'd11: fsm_tdata.order_ref_num[63:56] <= s_axis_tdata;
                            6'd12: fsm_tdata.order_ref_num[55:48] <= s_axis_tdata;
                            6'd13: fsm_tdata.order_ref_num[47:40] <= s_axis_tdata;
                            6'd14: fsm_tdata.order_ref_num[39:32] <= s_axis_tdata;
                            6'd15: fsm_tdata.order_ref_num[31:24] <= s_axis_tdata;
                            6'd16: fsm_tdata.order_ref_num[23:16] <= s_axis_tdata;
                            6'd17: fsm_tdata.order_ref_num[15:8] <= s_axis_tdata;
                            6'd18: fsm_tdata.order_ref_num[7:0] <= s_axis_tdata;

                            default: ;
                        endcase

                        case (fsm_tdata.msg_type)
                            MSG_ADD: begin
                                case (byte_index)
                                    6'd19: fsm_tdata.is_buy <= (s_axis_tdata == "B");

                                    // Shares @20 (4B)
                                    6'd20: fsm_tdata.shares[31:24] <= s_axis_tdata;
                                    6'd21: fsm_tdata.shares[23:16] <= s_axis_tdata;
                                    6'd22: fsm_tdata.shares[15:8] <= s_axis_tdata;
                                    6'd23: fsm_tdata.shares[7:0] <= s_axis_tdata;

                                    // Stock @24 (8B)
                                    6'd24: fsm_tdata.stock[63:56] <= s_axis_tdata;
                                    6'd25: fsm_tdata.stock[55:48] <= s_axis_tdata;
                                    6'd26: fsm_tdata.stock[47:40] <= s_axis_tdata;
                                    6'd27: fsm_tdata.stock[39:32] <= s_axis_tdata;
                                    6'd28: fsm_tdata.stock[31:24] <= s_axis_tdata;
                                    6'd29: fsm_tdata.stock[23:16] <= s_axis_tdata;
                                    6'd30: fsm_tdata.stock[15:8] <= s_axis_tdata;
                                    6'd31: fsm_tdata.stock[7:0] <= s_axis_tdata;

                                    // Price @32 (4B) (KEY NOTE: 4 IMPLIED DECIMALS (fixed pt))
                                    6'd32: fsm_tdata.price[31:24] <= s_axis_tdata;
                                    6'd33: fsm_tdata.price[23:16] <= s_axis_tdata;
                                    6'd34: fsm_tdata.price[15:8] <= s_axis_tdata;
                                    6'd35: fsm_tdata.price[7:0] <= s_axis_tdata;

                                    default: ;
                                endcase
                            end

                            // X's cancelled shares sit @19 just like E's executed shares
                            // X is only 23B long so it ends before the match num @23 (which X doesn't have)
                            MSG_EXC, MSG_CXL: begin
                                case (byte_index)
                                    6'd19: fsm_tdata.shares[31:24] <= s_axis_tdata;
                                    6'd20: fsm_tdata.shares[23:16] <= s_axis_tdata;
                                    6'd21: fsm_tdata.shares[15:8] <= s_axis_tdata;
                                    6'd22: fsm_tdata.shares[7:0] <= s_axis_tdata;

                                    // Match num @23 (8B) (the unique day execution ID)
                                    6'd23: fsm_tdata.match_num[63:56] <= s_axis_tdata;
                                    6'd24: fsm_tdata.match_num[55:48] <= s_axis_tdata;
                                    6'd25: fsm_tdata.match_num[47:40] <= s_axis_tdata;
                                    6'd26: fsm_tdata.match_num[39:32] <= s_axis_tdata;
                                    6'd27: fsm_tdata.match_num[31:24] <= s_axis_tdata;
                                    6'd28: fsm_tdata.match_num[23:16] <= s_axis_tdata;
                                    6'd29: fsm_tdata.match_num[15:8] <= s_axis_tdata;
                                    6'd30: fsm_tdata.match_num[7:0] <= s_axis_tdata;

                                    default: ;
                                endcase
                            end

                            // U: the ORIGINAL ref @11 already landed in order_ref_num above
                            // no side on the wire, the book keeps the old order's side
                            MSG_RPL: begin
                                case (byte_index)
                                    // New order ref num @19 (8B)
                                    6'd19: fsm_tdata.new_order_ref_num[63:56] <= s_axis_tdata;
                                    6'd20: fsm_tdata.new_order_ref_num[55:48] <= s_axis_tdata;
                                    6'd21: fsm_tdata.new_order_ref_num[47:40] <= s_axis_tdata;
                                    6'd22: fsm_tdata.new_order_ref_num[39:32] <= s_axis_tdata;
                                    6'd23: fsm_tdata.new_order_ref_num[31:24] <= s_axis_tdata;
                                    6'd24: fsm_tdata.new_order_ref_num[23:16] <= s_axis_tdata;
                                    6'd25: fsm_tdata.new_order_ref_num[15:8] <= s_axis_tdata;
                                    6'd26: fsm_tdata.new_order_ref_num[7:0] <= s_axis_tdata;

                                    // Shares @27 (4B) (the new TOTAL, not a change like E/X)
                                    6'd27: fsm_tdata.shares[31:24] <= s_axis_tdata;
                                    6'd28: fsm_tdata.shares[23:16] <= s_axis_tdata;
                                    6'd29: fsm_tdata.shares[15:8] <= s_axis_tdata;
                                    6'd30: fsm_tdata.shares[7:0] <= s_axis_tdata;

                                    // Price @31 (4B)
                                    6'd31: fsm_tdata.price[31:24] <= s_axis_tdata;
                                    6'd32: fsm_tdata.price[23:16] <= s_axis_tdata;
                                    6'd33: fsm_tdata.price[15:8] <= s_axis_tdata;
                                    6'd34: fsm_tdata.price[7:0] <= s_axis_tdata;

                                    default: ;
                                endcase
                            end

                            // H/h: the stock symbol @11 landed in order_ref_num above (unused, the locate already says which symbol)
                            MSG_ACT: begin
                                case (byte_index)
                                    6'd19: fsm_tdata.trading_state <= s_axis_tdata; // 'T'/'H'/'P'/'Q'
                                    default: ; // reserved @20 and the reason code @21 (4B) aren't needed
                                endcase
                            end

                            MSG_OPH: begin
                                case (byte_index)
                                    6'd19: fsm_tdata.market_code <= s_axis_tdata; // 'Q'/'B'/'X'
                                    6'd20: fsm_tdata.op_halt_action <= s_axis_tdata; // 'H'/'T'
                                    default: ;
                                endcase
                            end

                            MSG_DEL: ;
                            MSG_NONE: ;
                            default: ;
                        endcase // END OF MESSAGE! 
                        
                        // curr_len = total bytes
                        // the type's length and MoldUDP's boundary have to agree, or the msg can't be trusted
                        if (byte_index == curr_len - 6'd1 && s_axis_tlast) begin
                            // only hand the book what changes it; S, R, P, etc. are consumed and dropped here
                            if (fsm_tdata.msg_type != MSG_NONE) begin
                                fsm_tvalid <= 1'b1;
                            end
                            fsm_tdata.packet_cycle <= s_axis_tuser[63:32];
                            fsm_tdata.ingress_cycle <= s_axis_tuser[31:0];
                            state <= READ_TYPE;
                        end
                        else if (byte_index == curr_len - 6'd1 || s_axis_tlast) begin
                            msg_error <= 1'b1;
                            msg_error_count <= msg_error_count + 32'd1;
                            state <= s_axis_tlast ? READ_TYPE : SKIP_MSG;
                        end
                        else begin
                            byte_index <= byte_index + 6'd1;
                        end
                    end

                    SKIP_MSG: begin
                        if (s_axis_tlast) begin
                            state <= READ_TYPE;
                        end
                    end

                    default: begin
                        state <= READ_TYPE;
                    end
                endcase
            end
        end
    end

    skid_buffer #(
        .DATA_WIDTH ($bits(msg_t))
    ) sb (
        .clk (clk),
        .rst_n (rst_n),

        .s_tdata (fsm_tdata),
        .s_tvalid (fsm_tvalid),
        .s_tready (fsm_tready),

        .m_tdata (m_axis_tdata),
        .m_tvalid (m_axis_tvalid),
        .m_tready (m_axis_tready)
    );

    `ifdef SIM
        assert property(
            @(posedge clk) disable iff (!rst_n) // dont check during resets
            (m_axis_tvalid && !m_axis_tready) |=> m_axis_tvalid
        ) else $error("AXI error (tvalid dropped before we accepted from prev cycle handshake)");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (m_axis_tvalid && !m_axis_tready) |=> $stable(m_axis_tdata) // doesnt change next cycle
        ) else $error("AXI error (tdata changed while an offer was pending)");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (s_axis_tvalid && !s_axis_tready) |=> $stable(byte_index)
        ) else $error("consumed a byte even though not ready");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (m_axis_tvalid) |=> (m_axis_tdata.msg_type != MSG_NONE)
        ) else $error("message with no recognized type");
        // the handoff into the skid buffer follows the same AXI rule as the output (bug-15 dropped msgs right here)
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (fsm_tvalid && !fsm_tready) |=> (fsm_tvalid && $stable(fsm_tdata))
        ) else $error("dropped or changed a msg before the skid buffer took it");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (state == READ_BODY) |-> ((curr_len != 6'd0) && (byte_index < curr_len))
        ) else $error("walking a msg body past its length");
        // a msg boundary always resyncs the parser
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (s_axis_tvalid && s_axis_tready && s_axis_tlast) |=> (state == READ_TYPE)
        ) else $error("a msg's tlast didn't resync the parser");
        // a msg only goes out when its type's length and its tlast agree
        assert property(
            @(posedge clk) disable iff (!rst_n)
            $rose(fsm_tvalid) |-> $past(s_axis_tvalid && s_axis_tready && s_axis_tlast && state == READ_BODY && byte_index == curr_len - 6'd1)
        ) else $error("a msg went out without its length and tlast agreeing");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (msg_error_count != $past(msg_error_count)) |-> (msg_error && msg_error_count == $past(msg_error_count) + 32'd1)
        ) else $error("msg_error_count moved without a msg_error, or by more than 1");
    `endif

endmodule
