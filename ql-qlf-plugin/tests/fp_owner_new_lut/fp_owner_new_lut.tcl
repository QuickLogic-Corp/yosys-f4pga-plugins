# With -owner_cut, ql_fp_owner gives a LUT the block whose logic it holds, not the block
# that reads it (aurora2#3068). Each ROM LUT reads only a, so it holds only its ROM's logic.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

proc read_file {name} {
    set fh [open $name r]
    set text [read $fh]
    close $fh
    return $text
}

# The cell name of each LUT whose inputs are all bits of a, by its lowest a bit.
proc rom_luts {blif} {
    set luts {}
    set inputs {}
    foreach line [split $blif "\n"] {
        if {[regexp {^\.names (.*) \S+$} $line -> ins]} {
            set inputs $ins
        } elseif {[regexp {^\.subckt } $line]} {
            set inputs {}
        } elseif {[regexp {^\.cname (\S+)} $line -> cname] && $inputs ne {}} {
            set bits {}
            foreach net $inputs {
                if {![regexp {^a\[(\d+)\]$} $net -> bit]} { set bits {}; break }
                lappend bits $bit
            }
            if {[llength $bits] == 6} { lappend luts [lindex [lsort -integer $bits] 0] $cname }
            set inputs {}
        }
    }
    return $luts
}

set cases {lut6 {-no_abc9} abc9 {}}
# -de shells out to the de program, which CI runners and some installs lack.
if {[auto_execok de] ne {}} { lappend cases lut6_de {-no_abc9 -de delay} }
foreach {label options} $cases {
    design -reset
    read_verilog $::env(DESIGN_TOP).v
    $PASS_NAME -family qlf_k6n10f -top top {*}$options -blif fp_owner_new_lut.blif \
        -owner_table fp_owner_new_lut.json -owner_cut
    set table [read_file fp_owner_new_lut.json]
    set luts [rom_luts [read_file fp_owner_new_lut.blif]]

    if {[regexp {\$barrier} [read_file fp_owner_new_lut.blif]]} { error "$label: a \$barrier cell is left in the BLIF" }
    set failed {}
    foreach {low owner} {0 {\["p1", "c"\]} 6 {\["p2", "t"\]} 12 {\["p3"\]}} {
        set names [lmap {l n} $luts {expr {$l == $low ? $n : [continue]}}]
        if {[llength $names] != 1} { error "$label: expected one LUT reading only a\[[expr {$low + 5}]:$low\], found [llength $names]" }
        set name [string map {$ \\$ . \\. [ \\[ ] \\]} [lindex $names 0]]
        if {![regexp -line -- "\"name\": \"$name\", \"type\": \"\\\$lut\", \"owners\": \\\[$owner\\\]" $table]} {
            set row "[lindex $names 0]: not in the table"
            regexp -line -- "\"name\": \"$name\".*" $table row
            lappend failed "ROM LUT of a\[[expr {$low + 5}]:$low\]: $row"
        }
    }
    if {$failed ne {}} { error "$label: wrong owner:\n[join $failed \n]" }
}
