# ql_fp_owner: a top register that a child passes straight to its output stays the top's
# (aurora2#3065). The RTLIL is shaped as Verific imports it: `assign y = a` in the child is a
# $pos cell, which opt removes later, so the register's output becomes the child's port net.
yosys -import
if { [info procs quicklogic_eqn] == {} } { plugin -i ql-qlf }
yosys -import

set PASS_NAME synth_quicklogic
if { [info commands synth_ql] != {} } { set PASS_NAME synth_ql }

set rtlil {
module \top
  wire input 1 \clk
  wire width 4 input 2 \a
  wire width 4 output 3 \y
  wire width 4 output 4 \z
  wire width 4 \ra
  cell $dff $verific$ra_reg$design.v:3$7
    parameter \CLK_POLARITY 1
    parameter \WIDTH 4
    connect \CLK \clk
    connect \D \a
    connect \Q \ra
  end
  cell \child \u_c
    connect \clk \clk
    connect \a \ra
    connect \y \y
    connect \z \z
  end
end
module \child
  wire input 1 \clk
  wire width 4 input 2 \a
  wire width 4 output 3 \y
  wire width 4 output 4 \z
  wire width 4 \n
  cell $pos $verific$buf_3$design.v:8$29
    parameter \A_SIGNED 0
    parameter \A_WIDTH 4
    parameter \Y_WIDTH 4
    connect \A \a
    connect \Y \y
  end
  cell $add $verific$add_5$design.v:9$30
    parameter \A_SIGNED 0
    parameter \B_SIGNED 0
    parameter \A_WIDTH 4
    parameter \B_WIDTH 4
    parameter \Y_WIDTH 4
    connect \A \a
    connect \B 4'0001
    connect \Y \n
  end
  cell $dff $verific$z_reg$design.v:9$32
    parameter \CLK_POLARITY 1
    parameter \WIDTH 4
    connect \CLK \clk
    connect \D \n
    connect \Q \z
  end
end
}
set fh [open fp_owner_passthrough.il w]
puts $fh $rtlil
close $fh
read_rtlil fp_owner_passthrough.il
hierarchy -top top
$PASS_NAME -family qlf_k6n10f -top top -blif fp_owner_passthrough.blif -owner_table fp_owner_passthrough.json

proc file_text {path} {
    set fh [open $path r]
    set txt [read $fh]
    close $fh
    return $txt
}
set table [file_text fp_owner_passthrough.json]

# The top's flip-flops are the ones whose D is a top input a[k]; autoname may call them after y.
set ra [regexp -all -inline -line -- {^\.subckt \S+ C=clk D=a\[\d\] .*\n\.cname (\S+)$} [file_text fp_owner_passthrough.blif]]
if {[llength $ra] != 8} { error "expected the 4 flip-flops of ra in the BLIF, got: $ra" }
foreach {line name} $ra {
    if {![regexp -line -- "\\{\"name\": \"$name\",.*\\}" $table row]} { error "no atom $name in the owner table" }
    if {[string first {"owners": [[]]} $row] < 0} { error "$name, a register of the top, has another owner: $row" }
}
