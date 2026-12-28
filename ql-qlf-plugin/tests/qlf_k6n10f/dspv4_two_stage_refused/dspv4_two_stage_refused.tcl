# dspv4_two_stage_refused -- the two-stage output shape refused for one defect each, and with two
# defects, where every register stays named. Each shape is synthesised on its own, with debug
# lines on, and asserted on its own log and netlist.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

set LIB [file normalize [file join [file dirname [info script]] .. .. ..]]

read_verilog dspv4_two_stage_refused.v
design -save rtl

proc synth_one {top {prep ""} {flags ""}} {
    global PASS_NAME LIB
    design -load rtl
    hierarchy -top $top
    if { $prep ne "" } { eval $prep }
    tee -q -o synth_$top.log debug $PASS_NAME -family qlf_k6n10f -top $top -dspv4 -no_abc9 -lib_path $LIB/ {*}$flags
    yosys cd $top
    check -assert
}
proc log_has {top text} {
    set f [open synth_$top.log]
    set log [read $f]
    close $f
    if { [string first $text $log] < 0 } { error "$top: the log does not say: $text" }
}
proc log_lacks {top text} {
    set f [open synth_$top.log]
    set log [read $f]
    close $f
    if { [string first $text $log] >= 0 } { error "$top: the log should not say: $text" }
}
# The pattern's filter refused the offer, not emit(): every line with the text carries the "[pm] "
# marker, and there is at least one.
proc only_marked {top text} {
    set f [open synth_$top.log]
    set marked 0
    foreach line [split [read $f] "\n"] {
        if { [string first $text $line] < 0 } { continue }
        if { [string first {[pm] } $line] != 0 } { close $f; error "$top: emit() printed: $line" }
        incr marked
    }
    close $f
    if { $marked == 0 } { error "$top: no \[pm\] line says: $text" }
}
# The result-register heading names this many registers in all.
proc registers_named {top expected} {
    set f [open synth_$top.log]
    set total 0
    set inside 0
    foreach line [split [read $f] "\n"] {
        if { [string first "output register(s) left in fabric on a DSP result:" $line] >= 0 } { set inside 1; continue }
        if { $inside && [regexp {^ +([0-9]+) x  } $line -> n] } { incr total $n; continue }
        set inside 0
    }
    close $f
    if { $total != $expected } { error "$top: the log names $total result register(s), not $expected" }
}

# Keep on r1, through the gate's padding: r1 stays in fabric with its reason, and the cell takes
# neither register. -no_opt keeps the padding: the default flow's wreduce strips it from both flops.
synth_one first_kept_padded "" -no_opt
log_has first_kept_padded "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
log_has first_kept_padded "1 x  its output is marked keep"
only_marked first_kept_padded "the first output register's value is marked keep"

# r2 is not an extension of r1, so the gate fails and the check on r1's keep does not fire. r2
# keeps the reason the pattern's offer check gives it, and r1 the reason the one-register offer
# gives it.
synth_one first_kept_bad_pad
log_has first_kept_bad_pad "modes inferred: MULT x1"
select -assert-count 64 t:sdffre
log_has first_kept_bad_pad "1 x  the bits above the first register are not an extension of it"
log_has first_kept_bad_pad "1 x  it carries keep or a non-zero init"
log_lacks first_kept_bad_pad "the first output register's value is marked keep"

# r1 and r2 on different clocks. The cell takes r1 in its P bank; r2 stays in fabric with
# its reason.
synth_one second_other_clock
log_has second_other_clock "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 32 t:sdffre
log_has second_other_clock "1 x  its clock differs from the M register's"
only_marked second_other_clock "M register cannot be absorbed (its clock differs from the output register's)"

# Different clocks, through the gate's padding.
synth_one second_other_clock_padded "" -no_opt
log_has second_other_clock_padded "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 24 t:sdffre
log_has second_other_clock_padded "1 x  its clock differs from the M register's"
only_marked second_other_clock_padded "M register cannot be absorbed (its clock differs from the output register's)"

# r2 is not an extension of r1, so the gate fails and the clock check does not fire. r2 keeps
# the reason the pattern's offer check gives it, and the cell takes r1.
synth_one second_other_clock_bad_pad
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
log_has second_other_clock_bad_pad "1 x  the bits above the first register are not an extension of it"
log_lacks second_other_clock_bad_pad "clock differs"

# Different clocks plus a defect on r1: both registers stay in fabric, and both are named.
synth_one second_other_clock_first_init
select -assert-count 64 t:sdffre
registers_named second_other_clock_first_init 2

synth_one second_other_clock_first_reset
select -assert-count 64 t:sdffre
registers_named second_other_clock_first_reset 2

# Keep on r2's output wire. The P bank cannot hold it. The cell takes r1 in its P bank; r2
# stays in fabric with its reason.
synth_one second_kept
log_has second_kept "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 32 t:sdffre
log_has second_kept "1 x  it carries keep or a non-zero init"
only_marked second_kept "the output flop carries keep or a non-zero init"

# Keep on r2's cell.
synth_one second_cell_kept {yosys proc; yosys setattr -set keep 1 w:r2 %ci:+\[Q\] w:r2 %d}
log_has second_cell_kept "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 32 t:sdffre
log_has second_cell_kept "1 x  it carries keep or a non-zero init"
only_marked second_cell_kept "the output flop carries keep or a non-zero init"

# r2 has a power-up value.
synth_one second_init
log_has second_init "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 32 t:sdffre
log_has second_init "1 x  it carries keep or a non-zero init"
only_marked second_init "the output flop carries keep or a non-zero init"

# Keep on r2, through the gate's padding.
synth_one second_kept_padded "" -no_opt
log_has second_kept_padded "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 24 t:sdffre
log_has second_kept_padded "1 x  it carries keep or a non-zero init"
only_marked second_kept_padded "the output flop carries keep or a non-zero init"

# r2 is not an extension of r1, so the gate fails and the check on r2 does not fire. r2 keeps
# the reason the pattern's offer check gives it, and the cell takes r1.
synth_one second_kept_bad_pad
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
log_has second_kept_bad_pad "1 x  the bits above the first register are not an extension of it"
log_lacks second_kept_bad_pad "it carries keep or a non-zero init"

# Keep on r2 plus a defect on r1: both registers stay in fabric, and r1 stays named. With a
# power-up value r1's reason reads like r2's, so the block counts registers; with a reset it has
# its own text.
synth_one second_kept_first_init
select -assert-count 64 t:sdffre
registers_named second_kept_first_init 2

synth_one second_kept_first_reset
select -assert-count 64 t:sdffre
log_has second_kept_first_reset "it resets to a non-zero value"
registers_named second_kept_first_reset 2

# The gate's edges. An unsigned product pads with zeros, not its sign; -no_opt keeps the padding.
# A 32x18 product is 50 bits, so r1 is exactly as wide as P. Each is refused, by the clock check
# and by the keep check.
synth_one second_other_clock_unsigned "" -no_opt
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 24 t:sdffre
log_has second_other_clock_unsigned "1 x  its clock differs from the M register's"
only_marked second_other_clock_unsigned "M register cannot be absorbed (its clock differs from the output register's)"

synth_one second_kept_unsigned "" -no_opt
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 24 t:sdffre
log_has second_kept_unsigned "1 x  it carries keep or a non-zero init"
only_marked second_kept_unsigned "the output flop carries keep or a non-zero init"

synth_one second_other_clock_full_width
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 50 t:sdffre
log_has second_other_clock_full_width "1 x  its clock differs from the M register's"
only_marked second_other_clock_full_width "M register cannot be absorbed (its clock differs from the output register's)"

synth_one second_kept_full_width
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 50 t:sdffre
log_has second_kept_full_width "1 x  it carries keep or a non-zero init"
only_marked second_kept_full_width "the output flop carries keep or a non-zero init"
