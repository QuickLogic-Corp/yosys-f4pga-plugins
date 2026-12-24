# dspv4_two_stage_refused -- the two-stage output shape refused for one defect each. Each shape is
# synthesised on its own, with debug lines on, and asserted on its own log and netlist.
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

# B2, through the gate's padding: r1 stays in fabric with its reason, and the cell takes neither
# register. -no_opt keeps the padding: the default flow's wreduce strips it from both flops.
synth_one first_kept_padded "" -no_opt
log_has first_kept_padded "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
log_has first_kept_padded "1 x  its output is marked keep"
only_marked first_kept_padded "the first output register's value is marked keep"

# The gate's part 3 fails, so B2 does not fire: r2 keeps the reason emit() gives it, and r1 the
# reason the one-register offer gives it.
synth_one first_kept_bad_pad
log_has first_kept_bad_pad "modes inferred: MULT x1"
select -assert-count 64 t:sdffre
log_has first_kept_bad_pad "1 x  the bits above the first register are not an extension of it"
log_has first_kept_bad_pad "1 x  it carries keep or a non-zero init"
log_lacks first_kept_bad_pad "the first output register's value is marked keep"
