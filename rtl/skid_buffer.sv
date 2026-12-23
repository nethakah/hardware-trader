/* verilator lint_off UNUSEDSIGNAL */
/* verilator lint_off UNUSEDPARAM */

// a 2 slot buffer between 2 stages. s_tready only depends on what we hold, never on m_tready,
// so when the next stage stalls there's still a slot for the item already on its way
module skid_buffer #(
    parameter int DATA_WIDTH = 32
)(
    input logic clk,
    input logic rst_n,

    input logic [DATA_WIDTH-1:0] s_tdata,
    input logic s_tvalid,
    output logic s_tready,

    output logic [DATA_WIDTH-1:0] m_tdata,
    output logic m_tvalid,
    input logic m_tready
);
    typedef enum logic [1:0] {
        SLOTS0 = 2'd0, // empty
        SLOTS1 = 2'd1, // 1 held, in m_tdata
        SLOTS2 = 2'd2 // spare_data holds a 2nd, so upstream stalls
    } occupancy_enum;

    occupancy_enum occupancy;

    logic [DATA_WIDTH-1:0] spare_data;

    logic in_xfer;
    logic out_xfer;

    assign in_xfer = s_tvalid && s_tready;
    assign out_xfer = m_tvalid && m_tready;

    assign s_tready = (occupancy != SLOTS2);
    assign m_tvalid = (occupancy != SLOTS0);

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            occupancy <= SLOTS0;
            // the data doesn't need a reset, occupancy says if it's real
        end else begin
            case (occupancy)
                SLOTS0: begin
                    if (in_xfer) begin
                        m_tdata <= s_tdata;
                        occupancy <= SLOTS1;
                    end
                end

                SLOTS1: begin
                    if (in_xfer && out_xfer) begin
                        // 1 in, 1 out
                        m_tdata <= s_tdata;
                    end else if (in_xfer) begin
                        // next stage is stalled, so park it
                        spare_data <= s_tdata;
                        occupancy <= SLOTS2;
                    end else if (out_xfer) begin
                        occupancy <= SLOTS0;
                    end
                end

                SLOTS2: begin
                    // s_tready is low, so nothing can come in
                    if (out_xfer) begin
                        m_tdata <= spare_data;
                        occupancy <= SLOTS1;
                    end
                end
            
                default: begin
                    occupancy <= SLOTS0;
                end
            endcase
        end
    end

    `ifdef SIM
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (occupancy == SLOTS2) |-> !s_tready
        ) else $error("accepted input while full");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (occupancy == SLOTS0) |-> !m_tvalid
        ) else $error("offered data while empty");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            (m_tvalid && !m_tready) |=> (m_tvalid && $stable(m_tdata))
        ) else $error("output changed while it was waiting to be taken");
        assert property(
            @(posedge clk) disable iff (!rst_n)
            occupancy != 2'd3
        ) else $error("occupancy isn't 0, 1 or 2");
    `endif

endmodule
