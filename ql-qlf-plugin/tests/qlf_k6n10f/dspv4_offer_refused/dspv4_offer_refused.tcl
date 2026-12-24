# dspv4_offer_refused -- offers refused by the checks the pattern makes on the whole offer, just
# before it accepts it. Each shape is synthesised on its own, with debug lines on, and asserted on
# its own log and netlist.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

set LIB [file normalize [file join [file dirname [info script]] .. .. ..]]

read_verilog dspv4_offer_refused.v
design -save rtl

proc synth_one {top {flags ""}} {
    global PASS_NAME LIB
    design -load rtl
    hierarchy -top $top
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
# The pattern refused the offer, not emit(): every line with the text carries the "[pm] " marker,
# and there is at least one.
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

# The first sum has a second reader, q. The cell does not take the second adder, so p's adder
# stays in fabric and p lands on the C port.
synth_one sum_read_twice
log_has sum_read_twice "modes inferred: MULT_ADD_C x1"
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 1 t:QL_DSP4_C_DFFRE_50
log_has sum_read_twice "1 x  adder: the first sum has other readers, so this adder cannot join the cell"
only_marked sum_read_twice "the first adder's sum has"
