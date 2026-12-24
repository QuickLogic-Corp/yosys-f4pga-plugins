// Helpers shared by ql-dspv4.cc and ql-dspv4.pmg.
//
// The generated pattern header (pmgen/ql-dspv4-pm.h) defines its filters inline, so anything a filter
// calls has to be declared before that header is included. Include this file first, inside the
// private namespace, after kernel/yosys.h and USING_YOSYS_NAMESPACE.
#pragma once

// The P port is 50 bits and nothing above it.
static const int DSPV4_P_WIDTH = 50;

// True when `wide` carries `narrow` in its low bits and nothing but `narrow`'s
// sign (or zero, unsigned) above it. The relaxed indexes in ql-dspv4.pmg only
// compare the low bits, so every match that uses one needs this before the
// cell is absorbed: `p <= {m[0], m}` passes the index and is not an extension.
static bool dspv4_extends_cleanly(const SigSpec &wide, const SigSpec &narrow, bool is_signed)
{
    if (GetSize(wide) < GetSize(narrow) || wide.extract(0, GetSize(narrow)) != narrow)
        return false;
    SigBit pad = is_signed ? narrow[GetSize(narrow) - 1] : SigBit(State::S0);
    for (int i = GetSize(narrow); i < GetSize(wide); i++)
        if (wide[i] != pad)
            return false;
    return true;
}

// A `(* keep *)` anywhere on a value the DSP would stop producing.
//
// Fusing a cell into the DSP deletes the net between it and the next cell,
// which is exactly what the attribute asks synthesis not to do. Refusing the
// fused shape rather than the whole match means the matcher then offers the
// smaller one, so the kept net keeps a driver -- for
// `(* keep *) wire prod = a*b; s = prod + c` the multiply still lands in a DSP
// and only the addition stays in fabric.
static bool dspv4_sig_kept(const SigSpec &sig)
{
    for (auto &c : sig.chunks())
        if (c.wire != nullptr && c.wire->get_bool_attribute(ID::keep))
            return true;
    return false;
}

// A design flop the DSP cannot reproduce because of what the RTL asked for,
// rather than because of its shape.
//
//   keep  the designer asked for this register to survive synthesis, and
//         absorbing it deletes it.
//   init  a power-up value. The DSP's register banks have none to set -- the
//         leaves are `if (!R) Q <= 0; else if (E) Q <= D` with no initial
//         block -- so a non-zero init cannot be expressed. An init of x
//         imposes nothing, and one of 0 matches the bank, so both are fine.
//
// ql-dspv2.pmg checks both in its in_dffe / out_dffe subpatterns; this is the
// same rule for the banks DSP-V4 absorbs into.
static bool dspv4_flop_attrs_block(RTLIL::Cell *ff)
{
    if (ff->get_bool_attribute(ID::keep))
        return true;
    for (auto &c : ff->getPort(ID::Q).chunks()) {
        if (c.wire == nullptr)
            continue;
        if (c.wire->get_bool_attribute(ID::keep))
            return true;
        auto it = c.wire->attributes.find(ID::init);
        if (it == c.wire->attributes.end())
            continue;
        for (auto b : it->second.extract(c.offset, c.width))
            if (b != State::Sx && b != State::S0)
                return true;
    }
    return false;
}

// A refusal reason for one cell, as a pattern guard reports it.
struct Dspv4Report {
    RTLIL::Cell *cell;
    std::string reason;
};

// The pass's refuse() or refuse_register(), as the pattern's udata holds it.
using Dspv4Note = std::function<void(RTLIL::Cell *, std::string)>;

// Starts every debug line a check in the pattern prints; the test comparison strips it. A string
// literal, so it joins a format string and log_debug() still builds nothing when debug is off.
#define DSPV4_PATTERN_MARKER "[pm] "

// What a refusing check says: one debug line, and a reason for each cell it names.
struct Dspv4Refusal {
    std::string debug_line;
    std::vector<Dspv4Report> reports;
};

// Returns `cond`. When it is false, prints the refusal's line and tells `note` the reason for each
// cell, so a check that moved into the pattern still names every cell it named in emit(). The
// line starts with DSPV4_PATTERN_MARKER. `note` is note_refusal or
// note_register_refusal, and may be empty. `refusal` is called only when `cond` is false: a filter
// runs once per candidate per path, and log_id() keeps a copy of each name until the pass ends.
static bool dspv4_guard(bool cond, const Dspv4Note &note, const std::function<Dspv4Refusal()> &refusal)
{
    if (cond)
        return true;
    Dspv4Refusal said = refusal();
    log_debug(DSPV4_PATTERN_MARKER "%s\n", said.debug_line.c_str());
    if (note)
        for (auto &report : said.reports)
            note(report.cell, report.reason);
    return false;
}

// A flop another DSP has already claimed must not be claimed again. The two removal paths do
// not know about each other: pmgen's autoremove fires in the matcher's destructor, the operand and
// C chains are drained from pending_removal afterwards, and a flop in both is passed to
// module->remove() twice -- a crash at the drain, not a wrong netlist.
//
// It cost the cascade_shared_*_regout designs a crash. A product register is the M or P stage of
// its own multiply AND the C register of another multiply's adder:
//
//     cc_p_reg    <= a_cc * b_cc;                 // M or P stage here
//     ma1_mul_reg <= a1 * b_shared_reg;
//     ma1_p        = ma1_mul_reg + cc_p_reg;      // ...C register here
//
// Whichever multiply the matcher offers first takes it. The flop belongs to that DSP, and the
// smaller shape the matcher offers next does not need it. Only a flop taken by an operand walk can
// reach here: autoremove blacklists the ones pmgen took. Records no reason.
static bool dspv4_flop_unclaimed(const pool<RTLIL::Cell *> *absorbed, RTLIL::Cell *mul, RTLIL::Cell *flop)
{
    bool unclaimed = absorbed == nullptr || !absorbed->count(flop);
    return dspv4_guard(unclaimed, nullptr, [&] {
        return Dspv4Refusal{stringf("  %s: not fused -- flop %s is already absorbed by another DSP", log_id(mul), log_id(flop)), {}};
    });
}

// True when the DSP's result is signed: both operands of the cell that makes it are signed.
static bool dspv4_result_signed(RTLIL::Cell *out_cell)
{
    return out_cell->getParam(ID::A_SIGNED).as_bool() && out_cell->getParam(ID::B_SIGNED).as_bool();
}

// Why `ff` cannot be the register on `result`, or nullptr when it can.
//
// `ff` is indexed against `acc` when `acc` matched, so discarding
// `acc` leaves `ff` sitting behind an adder this DSP does not
// implement. Keeping it then drove the *later* stage's net from a DSP
// computing the earlier stage -- a3*b + ma2_p never happened, p_out
// took ma2_p's value, and ma2_p itself was left with no driver.
//
// Testing D against the result rather than special-casing that shape
// keeps the rule true for every combination of the optional matches.
//
// D may be WIDER than the result, with padding above it -- the pattern
// allows that and this is where the padding is verified. Sound for the
// same reason as the M register: P is 50 bits and carries the same
// extension the design put on D.
static const char *dspv4_result_register_refusal(const SigMap &sigmap, RTLIL::Cell *ff, const SigSpec &result, bool result_signed)
{
    SigSpec d = sigmap(ff->getPort(ID::D));
    SigSpec res = sigmap(result);
    SigBit pad = result_signed ? res[GetSize(res) - 1] : SigBit(State::S0);

    if (GetSize(d) < GetSize(res) || d.extract(0, GetSize(res)) != res)
        return "it does not register the DSP result";
    if (GetSize(d) > DSPV4_P_WIDTH)
        return "it is wider than the P port";
    for (int i = GetSize(res); i < GetSize(d); i++)
        if (d[i] != pad)
            return result_signed ? "the bits above the result are not a sign extension of it" : "the bits above the result are not zero";
    return nullptr;
}

// True when `second` registers `first`'s output, with only its sign (or zero) above it.
static bool dspv4_second_register_extends(const SigMap &sigmap, RTLIL::Cell *first, RTLIL::Cell *second, bool result_signed)
{
    return dspv4_extends_cleanly(sigmap(second->getPort(ID::D)), sigmap(first->getPort(ID::Q)), result_signed);
}

// True when emit() takes `first` into the M bank and `second` into P: the two-stage shape. It calls
// the two functions resolve_offer_late() calls, on the inputs that function has when there is no
// adder: the product is the result, and the multiply makes it. A check on `ff2` that fires only
// under this refuses only offers emit() would take as two stages. `sigmap` is the matcher's. The
// pass's sigmapper gives the same answer: both are built from the same module state, and neither
// changes during the run.
static bool dspv4_two_stage(const SigMap &sigmap, RTLIL::Cell *mul, RTLIL::Cell *add, RTLIL::Cell *first, RTLIL::Cell *second)
{
    if (add != nullptr)
        return false;
    bool product_signed = dspv4_result_signed(mul);
    return dspv4_result_register_refusal(sigmap, first, mul->getPort(ID::Y), product_signed) == nullptr &&
           dspv4_second_register_extends(sigmap, first, second, product_signed);
}

// In the two-stage shape the first register's output exists only inside the DSP, so a `keep`
// on it refuses the offer. The raw Q, not the sigmapped one: the keep sits on the wire the design
// named.
static bool dspv4_first_register_unkept(const SigMap &sigmap, const Dspv4Note &note, RTLIL::Cell *mul, RTLIL::Cell *add, RTLIL::Cell *first,
                                        RTLIL::Cell *second)
{
    bool unkept = !dspv4_sig_kept(first->getPort(ID::Q)) || !dspv4_two_stage(sigmap, mul, add, first, second);
    return dspv4_guard(unkept, note, [&] {
        return Dspv4Refusal{stringf("  %s: not fused -- the first output register's value is marked keep", log_id(mul)),
                            {{first, "its output is marked keep"}}};
    });
}

// The M and P banks share one clock pin, so in the two-stage shape both registers must be on
// one clock. Names both, as the pattern's offer check does for the adder shape.
static bool dspv4_two_stage_one_clock(const SigMap &sigmap, const Dspv4Note &note, RTLIL::Cell *mul, RTLIL::Cell *add, RTLIL::Cell *first,
                                      RTLIL::Cell *second)
{
    bool one_clock = sigmap(first->getPort(ID::CLK)) == sigmap(second->getPort(ID::CLK)) || !dspv4_two_stage(sigmap, mul, add, first, second);
    return dspv4_guard(one_clock, note, [&] {
        return Dspv4Refusal{stringf("  %s: not fused -- M register cannot be absorbed (its clock differs from the output register's), "
                                    "and the adder reads it",
                                    log_id(mul)),
                            {{first, "its clock differs from the output register's"}, {second, "its clock differs from the M register's"}}};
    });
}

// In the two-stage shape the second register goes in the P bank, which cannot hold a keep or a
// non-zero power-up value.
static bool dspv4_second_register_plain(const SigMap &sigmap, const Dspv4Note &note, RTLIL::Cell *mul, RTLIL::Cell *add, RTLIL::Cell *first,
                                        RTLIL::Cell *second)
{
    bool plain = !dspv4_flop_attrs_block(second) || !dspv4_two_stage(sigmap, mul, add, first, second);
    return dspv4_guard(plain, note, [&] {
        return Dspv4Refusal{
          stringf("  %s: not fused -- the output flop carries keep or a non-zero init, which the DSP's P register cannot express", log_id(mul)),
          {{second, "it carries keep or a non-zero init"}}};
    });
}
