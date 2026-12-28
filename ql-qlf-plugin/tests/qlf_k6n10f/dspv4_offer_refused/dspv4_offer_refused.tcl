# dspv4_offer_refused -- offers refused by the checks the pattern makes on the whole offer, just
# before it accepts it. Each shape is synthesised on its own, with debug lines on, and asserted on
# its own log and netlist.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

set LIB [file normalize [file join [file dirname [info script]] .. .. ..]]

# -icells: five shapes place a cell by hand.
read_verilog -icells dspv4_offer_refused.v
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
proc log_lacks {top text} {
    set f [open synth_$top.log]
    set log [read $f]
    close $f
    if { [string first $text $log] >= 0 } { error "$top: the log should not say: $text" }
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

# The first sum has a second reader, q. The cell does not take the second adder, so p's adder
# stays in fabric and p lands on the C port.
synth_one sum_read_twice
log_has sum_read_twice "modes inferred: MULT_ADD_C x1"
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 1 t:QL_DSP4_C_DFFRE_50
log_has sum_read_twice "1 x  adder: the first sum has other readers, so this adder cannot join the cell"
only_marked sum_read_twice "the first adder's sum has"

# A 51-bit product: the narrowest the P port cannot hold. The split pass then takes it in two cells.
synth_one mul_51
select -assert-count 2 t:QL_DSP4_MULT
log_has mul_51 "1 x  multiply: its 51-bit result exceeds the 50-bit P port"
only_marked mul_51 "not fused -- 51-bit result exceeds the 50-bit P port"

# A 50-bit C plus a product carries into bit 50. The adder stays in fabric, with all 51 bits.
synth_one add_51
log_has add_51 "modes inferred: MULT x1"
select -assert-count 51 t:adder_carry
log_has add_51 "1 x  adder: its 51-bit result exceeds the 50-bit P port"
only_marked add_51 "not fused -- 51-bit result exceeds the 50-bit P port"

# The second adder makes the 51-bit result. Both adders stay in fabric: the second, then the
# first in the next offer.
synth_one acc_c_51
log_has acc_c_51 "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
log_has acc_c_51 "2 x  adder: its 51-bit result exceeds the 50-bit P port"
only_marked acc_c_51 "not fused -- 51-bit result exceeds the 50-bit P port"

# The RTL keeps 17 of the 35 product bits, then adds at 35 bits. The adder stays in fabric.
synth_one product_cut_add
log_has product_cut_add "modes inferred: MULT x1"
select -assert-count 35 t:adder_carry
log_has product_cut_add "1 x  adder: the RTL cuts the product to 17 bits and reads above the cut"
only_marked product_cut_add "product bits but reads"

# The same cut, read by a 35-bit register. -no_opt keeps the register's zero padding: the default
# flow's wreduce strips it, and then nothing reads above the cut.
synth_one product_cut_reg -no_opt
log_has product_cut_reg "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 35 t:sdffre
log_has product_cut_reg "1 x  the RTL cuts the product to 17 bits and it reads above the cut"
only_marked product_cut_reg "product bits but reads"

# Two stages: r1 holds the 17 kept bits, p reads them at 35. r1 goes into P, p stays in fabric.
synth_one product_cut_two_stage -no_opt
log_has product_cut_two_stage "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 1 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 35 t:sdffre
log_has product_cut_two_stage "1 x  the RTL cuts the product to 17 bits and it reads above the cut"
only_marked product_cut_two_stage "product bits but reads"

# Two defects: p registers the second sum, not the cell's result, and the product is cut. Only
# the offer that holds p names it, so the check must not hide that reason.
synth_one product_cut_wrong_reg
log_has product_cut_wrong_reg "modes inferred: MULT x1"
log_has product_cut_wrong_reg "1 x  it does not register the DSP result"
log_has product_cut_wrong_reg "1 x  adder: the RTL cuts the product to 17 bits and reads above the cut"
registers_named product_cut_wrong_reg 1
only_marked product_cut_wrong_reg "product bits but reads"

# Two defects: p does not extend r1, and r1 reads the cut product at 35 bits. Both registers stay
# in fabric, each with its reason.
synth_one product_cut_bad_second -no_opt
log_has product_cut_bad_second "modes inferred: MULT x1"
select -assert-count 71 t:sdffre
log_has product_cut_bad_second "1 x  the bits above the first register are not an extension of it"
log_has product_cut_bad_second "1 x  the RTL cuts the product to 17 bits and it reads above the cut"
registers_named product_cut_bad_second 2
only_marked product_cut_bad_second "product bits but reads"

# The RTL keeps 36 of the 37 first-sum bits, then accumulates at 50. The cell takes a*b + c; the
# accumulating adder and p stay in fabric.
synth_one first_sum_cut
log_has first_sum_cut "modes inferred: MULT_ADD_C x1"
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 50 t:adder_carry
log_has first_sum_cut "1 x  adder: the RTL cuts the first sum to 36 bits and reads above the cut"
only_marked first_sum_cut "first-sum bits but reads"

# Two defects: p is wider than the P port, and the RTL cuts the first sum. Only the offer that
# holds p names it, so the check must not hide that reason. -no_opt keeps p's 51 bits.
synth_one first_sum_cut_wide_reg -no_opt
log_has first_sum_cut_wide_reg "modes inferred: MULT_ADD_C x1"
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
log_has first_sum_cut_wide_reg "1 x  it is wider than the P port"
log_has first_sum_cut_wide_reg "1 x  adder: the RTL cuts the first sum to 36 bits and reads above the cut"
registers_named first_sum_cut_wide_reg 1
only_marked first_sum_cut_wide_reg "first-sum bits but reads"

# r1 has a power-up value, which the M bank cannot hold. Neither register goes in; r1 is named.
synth_one m_init_two_stage
log_has m_init_two_stage "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 64 t:sdffre
log_has m_init_two_stage "1 x  it carries keep or a non-zero init"
registers_named m_init_two_stage 1
only_marked m_init_two_stage "M register cannot be absorbed (it carries keep or a non-zero init)"

# Two defects: p registers the second sum, not the cell's result, and m is marked keep. Only the
# offer that holds p names it, so the check must not hide that reason.
synth_one m_kept_wrong_reg
log_has m_kept_wrong_reg "modes inferred: MULT x1"
log_has m_kept_wrong_reg "1 x  it does not register the DSP result"
log_has m_kept_wrong_reg "1 x  adder: it reads an M register that cannot go in: it carries keep or a non-zero init"
registers_named m_kept_wrong_reg 2
only_marked m_kept_wrong_reg "M register cannot be absorbed (it carries keep or a non-zero init)"

# Two defects: m is marked keep, and p is on another clock. The refusal names p too; no other
# offer does.
synth_one m_kept_other_clock
log_has m_kept_other_clock "modes inferred: MULT x1"
log_has m_kept_other_clock "1 x  its clock differs from the M register's"
log_has m_kept_other_clock "1 x  adder: it reads an M register that cannot go in: it carries keep or a non-zero init"
registers_named m_kept_other_clock 2
only_marked m_kept_other_clock "M register cannot be absorbed (it carries keep or a non-zero init)"

# Two defects: r2 reads the cut product above the cut, and r1 has a power-up value. The cut check
# runs first and names r2; the next offer names r1. -no_opt keeps r2 at 16 bits: the default
# flow's wreduce cuts it to 12.
synth_one m_init_cut_two_stage -no_opt
log_has m_init_cut_two_stage "modes inferred: MULT x1"
select -assert-count 28 t:sdffre
log_has m_init_cut_two_stage "1 x  the RTL cuts the product to 12 bits and it reads above the cut"
log_has m_init_cut_two_stage "1 x  it carries keep or a non-zero init"
registers_named m_init_cut_two_stage 2
only_marked m_init_cut_two_stage "product bits but reads"
log_lacks m_init_cut_two_stage "M register cannot be absorbed"

# r1 resets to 5, and the M bank resets to zero. Neither register goes in; r1 is named.
synth_one m_reset_two_stage
log_has m_reset_two_stage "modes inferred: MULT x1"
select -assert-count 0 t:QL_DSP4_M_DFFR_50
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 64 t:sdffre
log_has m_reset_two_stage "1 x  it resets to a non-zero value, and the bank resets to zero"
registers_named m_reset_two_stage 1
only_marked m_reset_two_stage "M register cannot be absorbed (it resets to a non-zero value, and the bank resets to zero)"

# Two defects: p registers the second sum, not the cell's result, and m resets to 5. Only the
# offer that holds p names it, so the check must not hide that reason.
synth_one m_reset_wrong_reg
log_has m_reset_wrong_reg "modes inferred: MULT x1"
log_has m_reset_wrong_reg "1 x  it does not register the DSP result"
log_has m_reset_wrong_reg "1 x  adder: it reads an M register that cannot go in: it resets to a non-zero value, and the bank resets to zero"
registers_named m_reset_wrong_reg 2
only_marked m_reset_wrong_reg "M register cannot be absorbed (it resets to a non-zero value, and the bank resets to zero)"

# Two defects: m resets to 5, and p is on another clock. The refusal names p too; no other offer
# does.
synth_one m_reset_other_clock
log_has m_reset_other_clock "modes inferred: MULT x1"
log_has m_reset_other_clock "1 x  its clock differs from the M register's"
log_has m_reset_other_clock "1 x  adder: it reads an M register that cannot go in: it resets to a non-zero value, and the bank resets to zero"
registers_named m_reset_other_clock 2
only_marked m_reset_other_clock "M register cannot be absorbed (it resets to a non-zero value, and the bank resets to zero)"

# Two defects: r2 reads the cut product above the cut, and r1 resets to 5. The cut check runs
# first and names r2; the next offer names r1, for the P bank. -no_opt keeps r2 at 16 bits.
synth_one m_reset_cut_two_stage -no_opt
log_has m_reset_cut_two_stage "modes inferred: MULT x1"
select -assert-count 28 t:sdffre
log_has m_reset_cut_two_stage "1 x  the RTL cuts the product to 12 bits and it reads above the cut"
log_has m_reset_cut_two_stage "1 x  it resets to a non-zero value, and the P bank resets to zero"
registers_named m_reset_cut_two_stage 2
only_marked m_reset_cut_two_stage "product bits but reads"
log_lacks m_reset_cut_two_stage "M register cannot be absorbed"

# Two defects: m and p are on different clocks, and the RTL cuts the first sum. The cut check runs
# first and names the accumulating adder; no later offer holds it. The cell then takes m and the
# first adder.
synth_one m_clock_first_sum_cut
log_has m_clock_first_sum_cut "modes inferred: MULT_ADD_C x1"
select -assert-count 1 t:QL_DSP4_M_DFFR_50
select -assert-count 0 t:QL_DSP4_ACC_DFFRE_64
select -assert-count 50 t:adder_carry
log_has m_clock_first_sum_cut "1 x  adder: the RTL cuts the first sum to 36 bits and reads above the cut"
only_marked m_clock_first_sum_cut "first-sum bits but reads"
log_lacks m_clock_first_sum_cut "M register cannot be absorbed"

# An unsigned product with a bit above it that is not zero. m and the adder stay in fabric.
synth_one m_pad_unsigned
log_has m_pad_unsigned "modes inferred: MULT x1"
select -assert-count 35 t:adder_carry
select -assert-count 33 t:sdffre
log_has m_pad_unsigned "1 x  adder: it reads an M register that cannot go in: the bits above the product are not zero"
log_has m_pad_unsigned "1 x  the bits above the product are not zero"
only_marked m_pad_unsigned "M register cannot be absorbed (the bits above the product are not zero)"

# Two defects: p registers the second sum, not the cell's result, and m holds another bit above
# the product. Only the offer that holds p names it, so the check must not hide that reason.
synth_one m_pad_wrong_reg
log_has m_pad_wrong_reg "modes inferred: MULT x1"
log_has m_pad_wrong_reg "1 x  it does not register the DSP result"
log_has m_pad_wrong_reg "1 x  adder: it reads an M register that cannot go in: the bits above the product are not a sign extension of it"
registers_named m_pad_wrong_reg 2
only_marked m_pad_wrong_reg "M register cannot be absorbed (the bits above the product are not a sign extension of it)"

# The adder reads a signed M register with a zero above it. The adder stays in fabric.
synth_one adder_pad_m_register
log_has adder_pad_m_register "modes inferred: MULT x1"
select -assert-count 35 t:adder_carry
log_has adder_pad_m_register "1 x  adder: it reads the product padded with something other than its sign"
only_marked adder_pad_m_register "the adder reads the product with padding that is not a sign extension of it"

# Two defects: p registers the second sum, not the cell's result, and the adder reads the product
# with a zero above it. Only the offer that holds p names it, so the check must not hide that reason.
synth_one adder_pad_wrong_reg
log_has adder_pad_wrong_reg "modes inferred: MULT x1"
log_has adder_pad_wrong_reg "1 x  it does not register the DSP result"
log_has adder_pad_wrong_reg "1 x  adder: it reads the product padded with something other than its sign"
registers_named adder_pad_wrong_reg 1
only_marked adder_pad_wrong_reg "the adder reads the product with padding that is not a sign extension of it"

# The second adder reads {1'b1, s1}, not an extension of s1, so the offer leaves it out. q then
# registers a sum the cell does not make, yet q still reads back into the adder. The check
# refuses that offer; the next one, without q, folds a*b + c.
synth_one feedback_wrong_reg
log_has feedback_wrong_reg "modes inferred: MULT_ADD_C x1"
select -assert-count 36 t:adder_carry
select -assert-count 36 t:sdffre
log_has feedback_wrong_reg "1 x  it does not register the DSP result"
registers_named feedback_wrong_reg 1
only_marked feedback_wrong_reg "accumulator flop does not register the DSP result"

# p reads back into the adder but is wider than the P port. The register check names p for its
# width, then this check refuses the offer. It must not replace that reason with its own. -no_opt
# keeps p's 51 bits.
synth_one feedback_wide_reg -no_opt
log_has feedback_wide_reg "modes inferred: MULT x1"
select -assert-count 51 t:sdffre
log_has feedback_wide_reg "1 x  it is wider than the P port"
log_lacks feedback_wide_reg "1 x  it does not register the DSP result"
registers_named feedback_wide_reg 1
only_marked feedback_wide_reg "accumulator flop does not register the DSP result"

# An accumulator that subtracts and adds C has no control word. The check names both adders; a
# later offer folds the subtract as MULT_SUB_C, and the adding of C stays in fabric.
synth_one acc_sub_c
log_has acc_sub_c "modes inferred: MULT_SUB_C x1"
select -assert-count 1 t:QL_DSP4_C_DFFRE_50
select -assert-count 50 t:adder_carry
log_has acc_sub_c "1 x  adder: accumulate with a subtract and a C term has no control word"
only_marked acc_sub_c "not fused -- accumulate with a subtract and a C term has no control word"

# The RTL keeps the product, and folding the adder would delete it. The adder stays in fabric.
synth_one product_kept
log_has product_kept "modes inferred: MULT x1"
select -assert-count 35 t:adder_carry
log_has product_kept "1 x  adder: the product it reads is marked keep"
only_marked product_kept "the product is marked keep"

# Two defects: p registers the second sum, not the cell's result, and the product is kept. Only
# the offer that holds p names it, so the check must not hide that reason.
synth_one product_kept_wrong_reg
log_has product_kept_wrong_reg "modes inferred: MULT x1"
log_has product_kept_wrong_reg "1 x  it does not register the DSP result"
log_has product_kept_wrong_reg "1 x  adder: the product it reads is marked keep"
registers_named product_kept_wrong_reg 1
only_marked product_kept_wrong_reg "the product is marked keep"

# Two defects: the accumulator subtracts and adds C, and the product is kept. The control-word
# check runs first and names both adders. Only that offer holds the second adder, so this check
# must not hide that reason.
synth_one product_kept_acc_sub_c
log_has product_kept_acc_sub_c "modes inferred: MULT x1"
select -assert-count 50 t:adder_carry
log_has product_kept_acc_sub_c "2 x  adder: accumulate with a subtract and a C term has no control word"
log_lacks product_kept_acc_sub_c "adder: the product it reads is marked keep"
only_marked product_kept_acc_sub_c "the product is marked keep"

# The RTL keeps the product, and either register would take it inside the cell. The first offer
# names r2; the next one, without r2, names r1. Both stay in fabric.
synth_one result_kept_two_stage
log_has result_kept_two_stage "modes inferred: MULT x1"
select -assert-count 64 t:sdffre
log_has result_kept_two_stage "2 x  the value it registers is marked keep"
registers_named result_kept_two_stage 2
only_marked result_kept_two_stage "the registered value is marked keep"

# Two defects: r2 does not extend r1, and the product is kept. Only the offer that holds r2 names
# it, so the check must not hide that reason.
synth_one result_kept_bad_second
log_has result_kept_bad_second "modes inferred: MULT x1"
select -assert-count 64 t:sdffre
log_has result_kept_bad_second "1 x  the bits above the first register are not an extension of it"
log_has result_kept_bad_second "1 x  the value it registers is marked keep"
registers_named result_kept_bad_second 2
only_marked result_kept_bad_second "the registered value is marked keep"

# The accumulator's second adder is marked keep, so it stays in fabric. A later offer folds
# a*b + p without it.
synth_one acc_kept
log_has acc_kept "modes inferred: MULT_ADD_C x1"
select -assert-count 50 t:adder_carry
log_has acc_kept "1 x  adder: it is marked keep"
only_marked acc_kept "not fused -- second is marked keep"

# Two defects: p registers the second sum, not the cell's result, and the first adder is marked
# keep. Only the offer that holds p names it, so the check must not hide that reason.
synth_one adder_kept_wrong_reg
log_has adder_kept_wrong_reg "modes inferred: MULT x1"
log_has adder_kept_wrong_reg "1 x  it does not register the DSP result"
log_has adder_kept_wrong_reg "1 x  adder: it is marked keep"
registers_named adder_kept_wrong_reg 1
only_marked adder_kept_wrong_reg "not fused -- first is marked keep"

# The result register is marked keep, which the P bank cannot hold. It stays in fabric.
synth_one result_reg_kept
log_has result_reg_kept "modes inferred: MULT x1"
select -assert-count 32 t:sdffre
log_has result_reg_kept "1 x  it carries keep or a non-zero init"
registers_named result_reg_kept 1
only_marked result_reg_kept "the output flop carries keep or a non-zero init"

# The adder's result register has a power-up value. The adder folds; the register stays out.
synth_one result_reg_init_adder
log_has result_reg_init_adder "modes inferred: MULT_ADD_C x1"
select -assert-count 35 t:sdffre
log_has result_reg_init_adder "1 x  it carries keep or a non-zero init"
registers_named result_reg_init_adder 1
only_marked result_reg_init_adder "the output flop carries keep or a non-zero init"

# Two defects: k2 does not extend k1, and k1 is marked keep. Only the offer that holds k2 names
# it, so the check must not hide that reason.
synth_one result_reg_kept_bad_second
log_has result_reg_kept_bad_second "modes inferred: MULT x1"
select -assert-count 64 t:sdffre
log_has result_reg_kept_bad_second "1 x  it carries keep or a non-zero init"
log_has result_reg_kept_bad_second "1 x  the bits above the first register are not an extension of it"
registers_named result_reg_kept_bad_second 2
only_marked result_reg_kept_bad_second "the output flop carries keep or a non-zero init"
