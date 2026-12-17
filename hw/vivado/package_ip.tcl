# =============================================================================
# package_ip.tcl -- package the CRC32 RTL as a Vivado IP (IP Catalog)
#
#   VLNV : ego:user:crc32_axis:1.0     (IP Catalog > User Repository > UserIP)
#   out  : <repo>/ip_repo/crc32_axis_1.0/
#
# Run once (Vivado 2018.3), from any directory:
#   vivado -mode batch -source <repo>/hw/vivado/package_ip.tcl
# or in an open Vivado Tcl Console:
#   source <repo>/hw/vivado/package_ip.tcl
#
# Interfaces are inferred from the port names / X_INTERFACE attributes:
#   s_axi  (AXI4-Lite slave, memory map "s_axi" / address block "reg0")
#   s_axis (AXI4-Stream slave 32-bit, TKEEP + TLAST)
#   aclk / aresetn / irq (level-high interrupt)
# =============================================================================
set here     [file dirname [file normalize [info script]]]
set repo     [file normalize [file join $here .. ..]]
set rtl_dir  [file join $repo hw rtl]
set ip_dir   [file join $repo ip_repo crc32_axis_1.0]
set tmp_dir  [file join $repo ip_repo .pkg_tmp]
# the package part does not limit use: supported families is set to all Zynq-7000
set part     xc7z020clg400-1

file delete -force $ip_dir $tmp_dir
file mkdir $ip_dir

create_project pkg_crc32_axis $tmp_dir -part $part -force
add_files -norecurse [list [file join $rtl_dir crc32_axis_top.v] [file join $rtl_dir crc32_core.v]]
set_property top crc32_axis_top [current_fileset]
update_compile_order -fileset sources_1

ipx::package_project -root_dir $ip_dir -vendor ego -library user -taxonomy /UserIP \
    -import_files -set_current true -force

set core [ipx::current_core]
set_property name             crc32_axis                             $core
set_property version          1.0                                    $core
set_property display_name     "CRC32 AXI4-Stream Accelerator"        $core
set_property description      "IEEE 802.3 CRC-32, 4 bytes/clock, AXI4-Stream in, AXI4-Lite registers, level IRQ" $core
set_property vendor_display_name "ego-xz7 final project"             $core
set_property company_url      ""                                     $core
set_property supported_families {zynq Production} $core

# make sure the interrupt / clock associations are what the BD expects
set clk [ipx::get_bus_interfaces aclk -of_objects $core]
if {$clk ne ""} {
    set p [ipx::get_bus_parameters ASSOCIATED_BUSIF -of_objects $clk]
    if {$p eq ""} { set p [ipx::add_bus_parameter ASSOCIATED_BUSIF $clk] }
    set_property value s_axi:s_axis $p
}

puts "INFO: bus interfaces:"
foreach bi [ipx::get_bus_interfaces -of_objects $core] {
    puts "   [get_property NAME $bi]  ([get_property BUS_TYPE_NAME $bi], [get_property INTERFACE_MODE $bi])"
}

ipx::create_xgui_files $core
ipx::update_checksums  $core
ipx::check_integrity   $core
ipx::save_core         $core

close_project
file delete -force $tmp_dir
puts "INFO: IP packaged to $ip_dir"
puts "INFO: in your project: Settings > IP > Repository > + $repo/ip_repo  (add_crc32_pl.tcl does this for you)"
