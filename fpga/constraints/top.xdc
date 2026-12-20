# tighten/loosen to find what design achieves (+ add some margin)
create_clock -period 3.500 -name core_clk [get_ports core_clk]
# 10ns (100MHz) placeholder for synthesis (DMA clk comes from PS's AXI-HP interface)
create_clock -period 10.000 -name dma_clk [get_ports dma_clk]

# CDC: scoped constraints on the async_fifo crossing instead of set_clock_groups
# (clock groups beat set_max_delay, so they'd also wipe out any limit on how far apart the gray pointer bits arrive)
# gray pointers: each bit within 1 fast period, and the bits of 1 pointer within 1 fast period of each other,
# so the 2-FF sync only ever sees the old pointer or the new one, never a mix
set fast_period [get_property PERIOD [get_clocks core_clk]]
set_max_delay -datapath_only -from [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_q1_reg[*]}] $fast_period
set_bus_skew -from [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/w_ptr_gray_q1_reg[*]}] $fast_period
set_max_delay -datapath_only -from [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_q1_reg[*]}] $fast_period
set_bus_skew -from [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_reg[*]}] -to [get_cells -hier -filter {NAME =~ *u_fifo/r_ptr_gray_q1_reg[*]}] $fast_period
# the FIFO RAM is written on the DMA clock and read (async LUTRAM read) on the core clock
# a slot only gets read 2+ core cycles after its write lands (the write pointer sync), so 1 core period is plenty
set_max_delay -datapath_only -from [get_cells -hier -filter {NAME =~ *u_fifo/mem_reg*}] -to [get_clocks core_clk] $fast_period

# drive the clocks by the block buffer at the sites listed below
# note if u set with invalid site name itll fail silently
set_property HD.CLK_SRC BUFGCE_HDIO_X0Y2 [get_ports core_clk]
set_property HD.CLK_SRC BUFGCE_HDIO_X0Y3 [get_ports dma_clk]
