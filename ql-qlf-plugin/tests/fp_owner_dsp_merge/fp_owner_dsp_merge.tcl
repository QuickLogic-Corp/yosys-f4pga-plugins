# ql_fp_owner on multipliers opt_merge folds together: the DSP kept lists the owners of all
# of them (aurora2#3064).
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

read_verilog $::env(DESIGN_TOP).v
$PASS_NAME -family qlf_k6n10f -top top -blif fp_owner_dsp_merge.blif -owner_table fp_owner_dsp_merge.json

set fh [open fp_owner_dsp_merge.json r]
set table [read $fh]
close $fh

set dsps [regexp -all -line -- {"type": "QL_DSP[^"]*", "owners": } $table]
if {$dsps != 1} { error "expected the four multipliers on one DSP, found $dsps DSPs" }
if {![regexp -line -- {"type": "QL_DSP[^"]*", "owners": \[\["u_a"\], \["u_b"\], \["v_a"\], \["v_b"\]\]} $table]} {
    error "the DSP is not owned by u_a, u_b, v_a and v_b"
}
set srcs [regexp -all -line -- {"type": "sdffre", "owners": \[\["u_src"\]\]} $table]
if {$srcs != 8} { error "expected u_src's 8 flip-flops owned by u_src alone, found $srcs" }
if {[regexp -line -- {.*"owners": .*"u_one".*} $table row]} { error "an atom lists u_one, whose logic opt_expr removed: $row" }

# On the DSP-V4 path the DSP is lowered to leaves, each named after it: they take all its
# owners.
design -reset
set LIB [file normalize [file join [file dirname [info script]] .. ..]]
read_verilog $::env(DESIGN_TOP).v
$PASS_NAME -family qlf_k6n10f -top top -dspv4 -no_abc9 -lib_path $LIB/ -blif fp_owner_dsp_merge_v4.blif -owner_table fp_owner_dsp_merge_v4.json

set fh [open fp_owner_dsp_merge_v4.json r]
set table [read $fh]
close $fh

set leaves [regexp -all -line -- {"type": "QL_DSP4_[A-Z0-9_]+", "owners": } $table]
if {$leaves == 0} { error "no DSP-V4 leaf in the owner table" }
set owned [regexp -all -line -- {"type": "QL_DSP4_[A-Z0-9_]+", "owners": \[\["u_a"\], \["u_b"\], \["v_a"\], \["v_b"\]\]} $table]
if {$owned != $leaves} { error "$owned of $leaves DSP-V4 leaves are owned by u_a, u_b, v_a and v_b" }
