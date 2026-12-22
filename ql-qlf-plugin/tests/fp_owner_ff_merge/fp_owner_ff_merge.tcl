# ql_fp_owner on flip-flops opt_merge folds together: the one kept lists the owners of all
# of them (aurora2#3064).
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

read_verilog $::env(DESIGN_TOP).v
$PASS_NAME -family qlf_k6n10f -top top -blif fp_owner_ff_merge.blif -owner_table fp_owner_ff_merge.json

set fh [open fp_owner_ff_merge.json r]
set table [read $fh]
close $fh

proc count {table owners} {
    return [regexp -all -line -- "\"type\": \"sdffre\", \"owners\": \\\[$owners\\\]" $table]
}

set ab [count $table {\["u_a"\], \["u_b"\]}]
if {$ab != 4} { error "expected 4 flip-flops owned by u_a and u_b, found $ab" }
set pab [count $table {\["p_a"\], \["p_b"\]}]
if {$pab != 8} { error "expected both stages of p_a and p_b (8 flip-flops) owned by both, found $pab" }
set srcs [count $table {\["u_src"\]}]
if {$srcs != 4} { error "expected u_src's 4 flip-flops owned by u_src alone, found $srcs" }
if {[regexp -line -- {.*"owners": .*"u_m".*} $table row]} { error "an atom lists u_m, whose logic opt_expr removed: $row" }
