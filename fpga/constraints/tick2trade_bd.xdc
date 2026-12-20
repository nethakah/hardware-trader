# top level constraints for block design
# parsed after every ip's xdc
# clk_pl_0 feeds DMA and fifo write; clk_pl_1 feeds core and fifo read

# CDC: scoped constraints on the async_fifo crossing instead of set_clock_groups
# (clock groups beat set_max_delay, so they'd also wipe out any limit on how far apart the gray pointer bits arrive)
# gray pointers: each bit within 1 fast period, and the bits of 1 pointer within 1 fast period of each other,
# so the 2-FF sync only ever sees the old pointer or the new one, never a mix
set fast_period [get_property PERIOD [get_clocks clk_pl_1]]
set_max_delay -datapath_only -from [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_q1_reg[*]}] $fast_period
set_bus_skew -from [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_q1_reg[*]}] $fast_period
set_max_delay -datapath_only -from [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_q1_reg[*]}] $fast_period
set_bus_skew -from [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_q1_reg[*]}] $fast_period
# the FIFO RAM is written on the DMA clock and read (async LUTRAM read) on the core clock
# a slot only gets read 2+ core cycles after its write lands (the write pointer sync), so 1 core period is plenty
set_max_delay -datapath_only -from [get_cells -hier -filter {NAME =~ *u_fifo/mem_reg*}] -to [get_clocks clk_pl_1] $fast_period
# every other crossing (the AXI interconnect's clock converter into clk_pl_1) is inside Xilinx IP, which ships its own
# scoped CDC constraints. report_cdc after impl shows anything left unconstrained
