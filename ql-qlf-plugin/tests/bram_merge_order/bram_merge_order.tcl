# ql_tdpbram_merge and ql_sdpbram_merge pair split BRAM halves by clocks and hierarchy, not by
# cell order: modules that hold the same halves in different orders must give the same pairs.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

read_verilog -icells $::env(DESIGN_TOP).v

# The pairs one pass makes in one module; each pair keeps the order (first half, second half).
proc merged_pairs {module {pass ql_tdpbram_merge}} {
    set log pairs_$module.log
    tee -o $log debug $pass $module
    set fh [open $log r]
    set text [read $fh]
    close $fh
    set pairs {}
    foreach {all first second} [regexp -all -inline -line -- {Merging split BRAM cells (\S+) and (\S+) ->} $text] {
        lappend pairs [list $first $second]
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
set expected_sdp [lsort {{{u.s[1].a} {u.s[1].b}} {{u.s[2].a} {u.s[2].b}}}]

proc expect_pairs {module pairs expected} {
    if {$pairs ne $expected} { error "$module: BRAM halves paired as $pairs, expected $expected" }
}

foreach module {in_order reversed shuffled} {
    expect_pairs $module [merged_pairs $module] $expected
}
foreach module {sdp_in_order sdp_shuffled} {
    expect_pairs $module [merged_pairs $module ql_sdpbram_merge] $expected_sdp
}
expect_pairs odd [merged_pairs odd] {{{u.y[0].mem} {u.y[1].mem}}}
select -assert-count 1 odd/t:\$__QLF_TDP36K
foreach module {tie_ab tie_ba} {
    expect_pairs $module [merged_pairs $module] {{m.01 m.1}}
}
