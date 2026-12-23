# =============================================================================
# add_crc32_pl.tcl -- add AXI DMA (MM2S) + CRC32 AXI4-Stream IP to the
#                     SAMBA_CRC32_PL block design
#
# Precondition (from the PS hand-over): design_1 already contains
#   processing_system7_0, ps7_0_axi_periph, axi_gpio_0, axi_gpio_1,
#   xlconcat_0 (In0 = axi_gpio_0 irq, In1 = xlconstant_0 (0) placeholder or free,
#               dout -> IRQ_F2P[1:0]); FCLK_CLK0 = 50 MHz, rst_ps7_0_50M
#
# Usage: (1) package the IP once:  vivado -mode batch -source <repo>/hw/vivado/package_ip.tcl
#        (2) open SAMBA_CRC32_PL, Open Block Design, then in the Tcl Console:
#            source <repo>/hw/vivado/add_crc32_pl.tcl
#        If ip_repo/crc32_axis_1.0 does not exist the RTL is added as a module
#        reference instead (same cell name, same connections).
# then Generate Bitstream -> File > Export > Export Hardware (include bitstream)
#
# Result:
#   S_AXI_HP0 (32-bit) <- axi_dma_0/M_AXI_MM2S          (AXI Master: DDR read)
#   axi_dma_0/M_AXIS_MM2S -> crc32_axis_0/s_axis    (AXI4-Stream)
#   M_AXI_GP0 -> ps7_0_axi_periph -> axi_dma_0/S_AXI_LITE, crc32_axis_0/s_axi
#   crc32_axis_0/irq -> xlconcat_0/In1 -> IRQ_F2P[1]  (GIC 62, DT <0 30 4>)
# =============================================================================
set here    [file dirname [file normalize [info script]]]
set rtl_dir [file normalize [file join $here .. rtl]]
set ip_repo [file normalize [file join $here .. .. ip_repo]]
set crc     crc32_axis_0

set ps [get_bd_cells -filter {VLNV =~ "xilinx.com:ip:processing_system7:*"}]
if {$ps eq ""} { error "processing_system7 not found in the open block design" }
set psn [get_property NAME $ps]
set cc  [get_bd_cells -quiet xlconcat_0]
if {$cc eq ""} { error "xlconcat_0 not found (expected from SAMBA_CRC32_PS)" }

# ---- PS: HP0 for the DMA master ----------------------------------------------
set_property -dict [list \
    CONFIG.PCW_USE_S_AXI_HP0        {1}  \
    CONFIG.PCW_S_AXI_HP0_DATA_WIDTH {32} \
] $ps

# ---- AXI DMA: simple mode, MM2S only ------------------------------------------
set dma [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma axi_dma_0]
set_property -dict [list \
    CONFIG.c_include_sg              {0}  \
    CONFIG.c_include_s2mm            {0}  \
    CONFIG.c_include_mm2s            {1}  \
    CONFIG.c_sg_length_width         {23} \
    CONFIG.c_m_axi_mm2s_data_width   {32} \
    CONFIG.c_m_axis_mm2s_tdata_width {32} \
    CONFIG.c_mm2s_burst_size         {16} \
    CONFIG.c_include_mm2s_dre        {0}  \
] $dma

# ---- CRC32 IP: packaged IP from ip_repo (preferred) or RTL module reference ----
if {[file exists [file join $ip_repo crc32_axis_1.0 component.xml]]} {
    set repos [get_property ip_repo_paths [current_project]]
    if {[lsearch -exact $repos $ip_repo] < 0} {
        set_property ip_repo_paths [concat $repos [list $ip_repo]] [current_project]
    }
    update_ip_catalog -rebuild
    create_bd_cell -type ip -vlnv ego:user:crc32_axis:1.0 $crc
    puts "INFO: using packaged IP ego:user:crc32_axis:1.0"
} else {
    puts "WARNING: $ip_repo/crc32_axis_1.0 not found -> adding RTL as module reference"
    add_files -norecurse [glob -directory $rtl_dir *.v]
    update_compile_order -fileset sources_1
    create_bd_cell -type module -reference crc32_axis_top $crc
}

# AXI4-Stream: DMA -> CRC
connect_bd_intf_net [get_bd_intf_pins axi_dma_0/M_AXIS_MM2S] \
                    [get_bd_intf_pins crc32_axis_0/s_axis]

# AXI4-Lite control (GP0 via ps7_0_axi_periph)
foreach slv {/axi_dma_0/S_AXI_LITE /crc32_axis_0/s_axi} {
    apply_bd_automation -rule xilinx.com:bd_rule:axi4 -config [list \
        Clk_master {Auto} Clk_slave {Auto} Clk_xbar {Auto} \
        Master "/$psn/M_AXI_GP0" Slave $slv intc_ip {/ps7_0_axi_periph} master_apm {0}] \
        [get_bd_intf_pins $slv]
}

# AXI master: DMA -> HP0 -> DDR
apply_bd_automation -rule xilinx.com:bd_rule:axi4 -config [list \
    Clk_master {Auto} Clk_slave {Auto} Clk_xbar {Auto} \
    Master {/axi_dma_0/M_AXI_MM2S} Slave "/$psn/S_AXI_HP0" \
    intc_ip {Auto} master_apm {0}] [get_bd_intf_pins $psn/S_AXI_HP0]

# ---- interrupt: CRC done -> xlconcat_0/In1 -> IRQ_F2P[1] ----------------------
if {[get_property CONFIG.NUM_PORTS $cc] < 2} { set_property CONFIG.NUM_PORTS {2} $cc }
# In the PS project In1 is tied to 0 by xlconstant_0 -> remove that placeholder
set in1_net [get_bd_nets -quiet -of_objects [get_bd_pins xlconcat_0/In1]]
if {$in1_net ne ""} {
    set drv [get_bd_pins -quiet -of_objects $in1_net -filter {DIR == O}]
    set drv_cell [get_bd_cells -quiet -of_objects $drv]
    if {$drv_cell ne "" && [string match "*xlconstant*" [get_property VLNV $drv_cell]]} {
        puts "INFO: removing placeholder [get_property NAME $drv_cell] on xlconcat_0/In1"
        delete_bd_objs $in1_net
        if {[llength [get_bd_nets -quiet -of_objects [get_bd_pins -of_objects $drv_cell]]] == 0} {
            delete_bd_objs $drv_cell
        }
        set in1_net ""
    }
}
if {$in1_net ne ""} {
    puts "WARNING: xlconcat_0/In1 is already driven by something else - check the interrupt wiring by hand"
} else {
    connect_bd_net [get_bd_pins crc32_axis_0/irq] [get_bd_pins xlconcat_0/In1]
}

assign_bd_address
regenerate_bd_layout
validate_bd_design
save_bd_design

puts "INFO: address map"
catch {
    foreach seg [get_bd_addr_segs -of_objects [get_bd_addr_spaces $psn/Data]] {
        puts "   [format %-55s $seg] offset=[get_property OFFSET $seg] range=[get_property RANGE $seg]"
    }
}
puts "INFO: done. Next: Generate Bitstream -> Export Hardware (include bitstream)."
