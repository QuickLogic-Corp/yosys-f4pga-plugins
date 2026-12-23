// Helpers shared by ql-dspv4.cc and ql-dspv4.pmg.
//
// The generated pattern header (pmgen/ql-dspv4-pm.h) defines its filters inline, so anything a filter
// calls has to be declared before that header is included. Include this file first, inside the
// private namespace, after kernel/yosys.h and USING_YOSYS_NAMESPACE.
#pragma once

// The P port is 50 bits and nothing above it.
static const int DSPV4_P_WIDTH = 50;

// A `(* keep *)` anywhere on a value the DSP would stop producing.
//
// Fusing a cell into the DSP deletes the net between it and the next cell,
// which is exactly what the attribute asks synthesis not to do. Refusing the
// fused shape rather than the whole match means the matcher then offers the
// smaller one, so the kept net keeps a driver -- for
// `(* keep *) wire prod = a*b; s = prod + c` the multiply still lands in a DSP
// and only the addition stays in fabric.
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

// Returns `cond`. When it is false, prints the line and tells `note` the reason for each cell, so a
// check that moved into the pattern still names every cell it names in emit(). The line carries a
// fixed "[pm]" marker; the test comparison strips it. `note` is ud_note_refusal or
// ud_note_register_refusal, and may be empty before the pass has set it.
static bool dspv4_guard(bool cond, const std::function<void(RTLIL::Cell *, std::string)> &note, const std::vector<Dspv4Report> &reports,
                        const std::string &debug_line)
{
    if (cond)
        return true;
    log_debug("[pm] %s\n", debug_line.c_str());
    if (note)
        for (auto &report : reports)
            note(report.cell, report.reason);
    return false;
}
