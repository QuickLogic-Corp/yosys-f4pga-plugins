# ql_tdpbram_merge pairs split BRAM halves by clocks and hierarchy, not by cell order: three
# modules hold the same halves in three orders and must give the same pairs.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

read_verilog -icells $::env(DESIGN_TOP).v

proc merged_pairs {module} {
    set log pairs_$module.log
    tee -o $log debug ql_tdpbram_merge $module
    set fh [open $log r]
    set text [read $fh]
    close $fh
    set pairs {}
    foreach {all first second} [regexp -all -inline -line -- {Merging split BRAM cells (\S+) and (\S+) ->} $text] {
        lappend pairs [lsort [list $first $second]]
    }
    return [lsort $pairs]
}

set expected [lsort {
    {{u_core.stage[1].rom[0].mem} {u_core.stage[1].rom[1].mem}}
    {{u_core.stage[2].rom[0].mem} {u_core.stage[2].rom[1].mem}}
    {{u_core.stage[10].rom[0].mem} {u_core.stage[10].rom[1].mem}}
    {u_io.rx.mem.0 u_io.rx.mem.1}
    {{u_core.stage[2].extra.mem} u_io.fifo.mem}
}]

foreach module {in_order reversed shuffled} {
    set pairs [merged_pairs $module]
    if {$pairs ne $expected} { error "$module: BRAM halves paired as $pairs, expected $expected" }
}
