# dspv4_pmgen_still_folds -- shapes that sit next to a refusal and must still fold.
# Each is synthesised on its own and asserted on its own log and netlist.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

set LIB [file normalize [file join [file dirname [info script]] .. .. ..]]

read_verilog dspv4_pmgen_still_folds.v
design -save rtl

proc synth_one {top {flags ""}} {
    global PASS_NAME LIB
    design -load rtl
    hierarchy -top $top
    tee -q -o synth_$top.log $PASS_NAME -family qlf_k6n10f -top $top -dspv4 -no_abc9 -lib_path $LIB/ {*}$flags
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

# Nothing is left in fabric beside a DSP, so no register line and no refusal line may appear.
proc nothing_left {top} {
    log_lacks $top "left in fabric beside a DSP"
    log_lacks $top "left in fabric on a DSP result"
}

synth_one two_stage
select -assert-count 1 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
nothing_left two_stage

# -no_opt keeps the padding: the default flow's wreduce strips it from both flops.
synth_one two_stage_padded -no_opt
select -assert-count 1 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
nothing_left two_stage_padded

synth_one two_dsps
select -assert-count 2 t:QL_DSP4_ACC_DFFRE_64
nothing_left two_dsps

synth_one adder_m
log_has adder_m "modes inferred: MULT_ADD_C x1"
select -assert-count 1 t:QL_DSP4_M_DFFR_50
nothing_left adder_m

synth_one adder_m_reset_zero
log_has adder_m_reset_zero "modes inferred: MULT_ADD_C x1"
select -assert-count 1 t:QL_DSP4_M_DFFR_50
nothing_left adder_m_reset_zero

synth_one adder_m_registered
log_has adder_m_registered "modes inferred: MULT_ADD_C x1"
select -assert-count 1 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
nothing_left adder_m_registered

# -no_opt keeps the padding: the default flow's wreduce strips it.
synth_one adder_m_padded -no_opt
log_has adder_m_padded "modes inferred: MULT_ADD_C x1"
select -assert-count 1 t:QL_DSP4_M_DFFR_50
nothing_left adder_m_padded

# -no_opt keeps the extra bit: the default flow's wreduce strips it.
synth_one adder_padded -no_opt
log_has adder_padded "modes inferred: MULT_ADD_C x1"
nothing_left adder_padded

# The same, unsigned: the extra bit is zero.
synth_one adder_padded_unsigned -no_opt
log_has adder_padded_unsigned "modes inferred: MULT_ADD_C x1"
nothing_left adder_padded_unsigned

synth_one acc_50
log_has acc_50 "modes inferred: MULT_ACC x1"
nothing_left acc_50

synth_one mul_50
log_has mul_50 "modes inferred: MULT x1"
select -assert-count 0 t:adder_carry
nothing_left mul_50

synth_one acc_c_50
log_has acc_c_50 "modes inferred: MULT_ACC_C x1"
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
nothing_left acc_c_50

synth_one acc_c_49
log_has acc_c_49 "modes inferred: MULT_ACC_C x1"
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
nothing_left acc_c_49
