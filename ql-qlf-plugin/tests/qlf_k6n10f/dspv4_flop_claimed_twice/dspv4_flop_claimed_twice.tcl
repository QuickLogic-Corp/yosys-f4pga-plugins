# dspv4_flop_claimed_twice -- a flop the first DSP took as its C register is not taken again by the
# second DSP, in each slot the second multiply offers it. Each shape is synthesised on its own,
# with debug lines on, and asserted on its own log and netlist.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

set LIB [file normalize [file join [file dirname [info script]] .. .. ..]]

read_verilog dspv4_flop_claimed_twice.v
design -save rtl

proc synth_one {top} {
    global PASS_NAME LIB
    design -load rtl
    hierarchy -top $top
    tee -q -o synth_$top.log debug $PASS_NAME -family qlf_k6n10f -top $top -dspv4 -no_abc9 -lib_path $LIB/
    yosys cd $top
    check -assert
}
proc log_has {top text} {
    set f [open synth_$top.log]
    set log [read $f]
    close $f
    if { [string first $text $log] < 0 } { error "$top: the log does not say: $text" }
}
# The pattern's filter refused the flop, not emit(): every line with the text carries the "[pm] "
# marker, and there is at least one. With `expected`, there are exactly that many.
proc only_marked {top text {expected ""}} {
    set f [open synth_$top.log]
    set marked 0
    foreach line [split [read $f] "\n"] {
        if { [string first $text $line] < 0 } { continue }
        if { [string first {[pm] } $line] != 0 } { close $f; error "$top: emit() printed: $line" }
        incr marked
    }
    close $f
    if { $marked == 0 } { error "$top: no \[pm\] line says: $text" }
    if { $expected ne "" && $marked != $expected } { error "$top: $marked \[pm\] lines say: $text, not $expected" }
}

# x is in the first cell's C bank. The second cell is a bare multiply: no M, no P register. Two
# refusals: x offered as the second multiply's M register, then as its P register. The M refusal
# changes no netlist and no reason (see the .v), so its line is all that shows it ran.
synth_one m_and_p
log_has m_and_p "modes inferred: MULT_ADD_C x1, MULT x1"
select -assert-count 2 t:QL_DSP4_MULT
select -assert-count 1 t:QL_DSP4_C_DFFRE_50
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
only_marked m_and_p "is already absorbed by another DSP" 2

# x is in the first cell's C bank. The second cell keeps r1 in P and does not take x.
synth_one second_stage
log_has second_stage "modes inferred: MULT_ADD_C x1, MULT x1"
select -assert-count 2 t:QL_DSP4_MULT
select -assert-count 1 t:QL_DSP4_C_DFFRE_50
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
only_marked second_stage "is already absorbed by another DSP"
