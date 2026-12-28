#include "kernel/sigtools.h"
#include "kernel/yosys.h"
#include "ql-chain-max.h"

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

#include "dspv4_modes.inc"
// clang-format off
// The pattern header calls the helpers, so they come first.
#include "ql-dspv4-helpers.h"
#include "pmgen/ql-dspv4-pm.h"
// clang-format on

// ============================================================================
// DSP-V4 inference.
//
// Turns generic RTL into QL_DSP4 cells directly -- no intermediate cell (IN-3).
// The techmap (dsp4_logical_map.v) then lowers each QL_DSP4 into dsp4_logical
// leaves, which is the same path Synplify and the ql_dspv2_to_dspv4 bridge take,
// so inference does not get its own lowering to keep in step.
//
// Control words are not written here. They come from dspv4_modes.inc, generated
// from dspv4_modes.yaml, which also drives the verification harness (CR-3): a
// mode this pass can emit is a mode verify_techmap.py checks.
//
// Scope is Phase 2: MULT, MULT_ADD_C, MULT_SUB_C, MULT_ACC and MULT_ACC_C
// (IN-5).
//
// A multiply this pass cannot place stays a $mul, and every survivor is named
// by a log_debug at the end of execute() (IN-7) -- a silent fallback to fabric
// is prohibited, because it looks like success and costs QoR. Note the
// distinction the log makes:
//
//   "not fused"  this SHAPE does not fit, and the matcher will offer a smaller
//                one -- the multiply itself usually still gets a DSP.
//   "left soft"  the multiply is still in the netlist once the matcher is done.
//
// Only the second is counted. Anything wider than the 32x18 ports lands in the
// first category on its own, but synth_quicklogic does not stop there: it runs
// mul2dsp.v over the survivors to split them into 32x18 pieces and calls this
// pass a second time, so a wide multiply reaches several DSPs rather than
// fabric. Hence clear_flags() has to reset the counters.
// ============================================================================

// Look a mode up by name. A miss is a programming error rather than a user
// error: the names here are compiled in, so it means the table and this pass
// disagree about what exists.
static const Dspv4Mode &dspv4_mode(const char *name)
{
    for (size_t i = 0; i < DSPV4_MODE_COUNT; i++)
        if (!strcmp(DSPV4_MODES[i].name, name))
            return DSPV4_MODES[i];
    log_error("ql_dspv4: mode '%s' is not in dspv4_modes.inc.\n"
              "  The mode table is generated from dspv4_modes.yaml; regenerate\n"
              "  it with aurora2 scripts/dspv4/gen_mode_table.py.\n",
              name);
}

// Apply a mode's control word to a QL_DSP4 cell. Widths match the YAML's
// declared field widths, checked at generation time.
static void dspv4_apply_mode(RTLIL::Cell *cell, const Dspv4Mode &m)
{
    cell->setParam(ID(OPMODE), RTLIL::Const(m.opmode, 9));
    cell->setParam(ID(ALUMODE), RTLIL::Const(m.alumode, 2));
    cell->setParam(ID(INMODE), RTLIL::Const(m.inmode, 5));
    cell->setParam(ID(CARRYINSEL), RTLIL::Const(m.carryinsel, 3));
    cell->setParam(ID(USE_SIMD), RTLIL::Const(m.use_simd, 2));
    cell->setParam(ID(AMULTSEL), RTLIL::Const(m.amultsel, 1));
    cell->setParam(ID(BMULTSEL), RTLIL::Const(m.bmultsel, 1));
    cell->setParam(ID(PREADDINSEL), RTLIL::Const(m.preaddinsel, 1));

    // The reverse-subtract direction computes ~Z + (W+X+Y) + CIN, which is
    // (W+X+Y) - Z only at CIN=1; every other direction wants CIN=0. Keying on
    // ALUMODE alone is safe because every such mode carries CARRYINSEL=000,
    // which routes the ALU's carry-in from this port rather than from CCIN.
    //
    // Both values are tied explicitly. Left open, CIN reaches the ALU leaf as
    // an undriven wire that only the default flow's `opt -undriven` cleans up;
    // under -no_opt `check` reported it on every DSP.
    //
    // CIN=1 is also what makes RSUB_AB_C correct: it came from the spreadsheet
    // with CARRYINSEL=000 and no carry-in, so it was off by one -- latent only
    // because nothing selected it.
    cell->setPort(ID(CIN), m.alumode == 1 ? RTLIL::State::S1 : RTLIL::State::S0);
}

// A flattened cell keeps its instance path only in its private name
// ($flatten\core.\u_mul0.$mul$...), which autoname later discards. Naming the DSP
// inside that instance keeps it under core.u_mul0 for region constraints.
static RTLIL::IdString dspv4_cell_name(RTLIL::Module *module, RTLIL::Cell *mul)
{
    static const std::string prefix = "$flatten";
    const std::string &name = mul->name.str();
    size_t leaf = name.find(".$");
    if (name.compare(0, prefix.size(), prefix) != 0 || leaf == std::string::npos)
        return NEW_ID;
    std::string scope;
    for (char c : name.substr(prefix.size(), leaf - prefix.size()))
        if (c != '\\')
            scope += c;
    return module->uniquify("\\" + scope + ".QL_DSP4");
}

// Port widths on QL_DSP4. A is the 32-bit multiplier operand, B the 18-bit one.
static const int DSPV4_A_WIDTH = 32;
static const int DSPV4_B_WIDTH = 18;
static const int DSPV4_C_WIDTH = 50;
// The pre-adder's dedicated operand. 27 bits, NOT 32 -- the pre-adder result AD
// is 32 bits wide but the D input feeding it is narrower.
static const int DSPV4_D_WIDTH = 27;

// How much of the pre-adder result reaches each multiplier port. Neither
// path saturates: AD wraps, and nothing reports it.
static const int DSPV4_AD_A_WIDTH = 32;
static const int DSPV4_AD_B_WIDTH = 18;

// Operand register stages the DSP can hold (Phase 3, T3.2). This is the
// hardware limit, not a policy choice: AREG0 drives QL_DSP4_A1_DFFRE_32 and
// AREG1 drives A2_DFFRE_32, and there is no third stage.
static const int DSPV4_MAX_OPERAND_STAGES = 2;

// Distinct clock-enable signals a cell may use. The tile feeds all five CE pins
// from a 3-input crossbar (vpr.xml: `complete` on dsp.IC0[0..2] driving
// cea/ceb/cec/ced/cep), so a fourth enable has nowhere to route. ffb 4.2.5
// records this as a DRC because the mux sits outside the DSP RTL and is
// invisible to the cell's own definition.
static const int DSPV4_MAX_CE_SIGNALS = 3;

// C has ONE register stage (a single QL_DSP4_C_DFFRE_50), where A and B have two.
// A design that registers C more deeply keeps the surplus in fabric.
static const int DSPV4_MAX_C_STAGES = 1;

// D has ONE register stage as well (a single QL_DSP4_D_DFFRE_27), sitting in
// front of the pre-adder. The AD register after the pre-adder is a separate
// bank and is handled separately -- it is not a second D stage.
static const int DSPV4_MAX_D_STAGES = 1;

// Extend a signal to a port width, honouring the source cell's signedness.
// IN-9: operands narrower than the port are extended, not silently truncated.
static SigSpec dspv4_fit(RTLIL::Module *module, SigSpec sig, int width, bool is_signed)
{
    if (GetSize(sig) > width)
        return sig.extract(0, width);
    sig.extend_u0(width, is_signed);
    (void)module;
    return sig;
}

// True when one wire bit is in both signals, after sigmap. Constant bits
// have no wire and never count. Used to keep an addend that overlaps the
// multiply's other operand off the X side. The pre-adder computes D +/- X:
// D comes in on its own port, X on port A or port B through one mux.
static bool dspv4_operands_overlap(SigMap &sigmap, const SigSpec &a, const SigSpec &b)
{
    pool<SigBit> on_a;
    for (SigBit bit : sigmap(a))
        if (bit.wire != nullptr)
            on_a.insert(bit);
    for (SigBit bit : sigmap(b))
        if (bit.wire != nullptr && on_a.count(bit))
            return true;
    return false;
}

// Strip an extension the RTL applied to an operand before the multiply.
//
// The register walk keys on a flop's exact Q, so an operand written as
// {1'b0, x} or {{n{x[msb]}}, x} hides the register behind a concat and the
// stage is never absorbed -- `a2 * $signed({1'b0, b2})` absorbs A's two stages
// and none of B's. The DSP re-applies the extension itself at the port width in
// dspv4_fit, so the design's copy is redundant when the operand is signed.
// Repeated top bits of an unsigned operand are part of its value and stay.
//
// Signedness has to follow the strip. {1'b0, x} is precisely what makes an
// UNSIGNED x signed; dropping the zero while still calling the operand signed
// would turn a zero-extension into a sign-extension, and any value with its top
// bit set would read as negative. That is a wrong answer that no structural
// check would see, so the zero case forces is_signed false and lets dspv4_fit
// zero-extend it back.
static SigSpec dspv4_strip_extension(SigSpec sig, bool &is_signed)
{
    int n = GetSize(sig);
    if (n < 2)
        return sig;

    // Zero-extension: any run of constant zeros at the top, however short.
    if (sig[n - 1] == State::S0) {
        int i = n - 1;
        while (i > 0 && sig[i] == State::S0)
            i--;
        is_signed = false;
        return sig.extract(0, i + 1);
    }

    // Sign-extension: the top bits are copies of the value's own MSB, so one
    // copy is kept and the operand stays signed. Only a signed operand has
    // one. On an unsigned operand those copies are value bits: {x[7], x} is
    // x + 256 * x[7], and dropping them would change the number multiplied.
    if (!is_signed)
        return sig;
    SigBit top = sig[n - 1];
    if (top.wire == nullptr)
        return sig; // constant one-fill: not an extension
    int i = n - 2;
    while (i >= 0 && sig[i] == top)
        i--;
    if (i + 2 < n)
        return sig.extract(0, i + 2);
    return sig;
}

// Bits needed to hold the signed value, after stripping a redundant
// sign-extension run. Shared with ql_dsp4_check.
static int signed_width(const SigSpec &sig)
{
    int n = GetSize(sig);
    if (n <= 1)
        return n;
    int i = n - 2;
    while (i >= 0 && sig[i] == sig[n - 1])
        i--;
    return i + 2;
}

// Bits a signed number needs to hold the operand. An unsigned operand's top bits
// are value bits, not sign copies: an all-ones constant is large, not -1.
static int operand_signed_width(const SigSpec &sig, bool is_signed)
{
    if (is_signed)
        return signed_width(sig);
    SigSpec with_zero_on_top = sig;
    with_zero_on_top.append(State::S0);
    return signed_width(with_zero_on_top);
}

// Signed bits the pre-adder's wider operand needs.
static int preadder_operand_width(const RTLIL::Cell *preadd)
{
    return std::max(operand_signed_width(preadd->getPort(ID::A), preadd->getParam(ID::A_SIGNED).as_bool()),
                    operand_signed_width(preadd->getPort(ID::B), preadd->getParam(ID::B_SIGNED).as_bool()));
}

// Signed bits the pre-adder's exact result needs: one more than its wider
// operand. A difference of two unsigned values stays inside that operand's range.
static int preadder_sum_width(const RTLIL::Cell *preadd)
{
    bool unsigned_difference = preadd->type == ID($sub) && !preadd->getParam(ID::A_SIGNED).as_bool() && !preadd->getParam(ID::B_SIGNED).as_bool();
    return preadder_operand_width(preadd) + (unsigned_difference ? 0 : 1);
}

// Bits the adder's own result needs to hold its exact value. An unsigned sum is
// never negative, so it needs no sign bit.
static int preadder_result_width(const RTLIL::Cell *preadd)
{
    bool unsigned_sum = preadd->type == ID($add) && !preadd->getParam(ID::A_SIGNED).as_bool() && !preadd->getParam(ID::B_SIGNED).as_bool();
    return preadder_sum_width(preadd) - (unsigned_sum ? 1 : 0);
}

// Drive a design signal from a DSP output port that is wider than it. The port
// keeps its full width -- the techmap and the leaves expect 50 bits -- and only
// the low bits reach the design.
//
// The narrower-than-port direction is the only one that is safe. This used to
// answer a wider `dst` with dst.extract(0, width), which silently left the top
// bits of the design's net undriven. The pattern's offer check now refuses an
// offer whose result is wider than the port, and resolve_offer_late() leaves
// out a first result register that is wider. A second result register is not
// checked for width, so the assert is what stops one: it fails loudly rather
// than reintroduce a truncation no downstream check would catch.
static SigSpec dspv4_wide_out(RTLIL::Module *module, SigSpec dst, int width)
{
    log_assert(GetSize(dst) <= width);
    if (GetSize(dst) == width)
        return dst;
    SigSpec wide = module->addWire(NEW_ID, width);
    module->connect(dst, wide.extract(0, GetSize(dst)));
    return wide;
}

// The modes whose C operand may become a PCIN link, each with the mode the
// cell takes once it reads PCIN instead.
static const std::map<std::string, std::string> CASCADE_WORD = {
  {"MULT_ADD_C", "MULT_ADD"},
  {"PREADD_A_MULT_B_C", "PREADD_A_MULT_B_CASC"},
};

// Modes whose C operand reads another DSP's P shifted right by 17 bits (the
// PCIN>>17 path), each with the mode the cell takes once the link is wired.
static const std::map<std::string, std::string> PCIN17_WORD = {
  {"MULT_ADD_C", "MULT_ADD_PCIN17"},
};

static const char *const CASCADE_READ_UNSIGNED = "link is read unsigned, and PCIN sign-extends";
static const char *const CASCADE_PCIN17_READ_UNSIGNED = "link is read unsigned, and PCIN>>17 sign-extends";
static const char *const CASCADE_PCIN17_READ_OTHER = "link is read with bits above it that are not a sign extension";
static const char *const CASCADE_REGISTERED = "consumer registered the link (CREG), and PCIN has no register";
static const char *const CASCADE_TOO_NARROW = "RTL sum is too narrow for the source's P range";
static const char *const CASCADE_NO_FORMULA = "source mode has no P range formula; the full port is assumed";
static const char *const CASCADE_LOOP = "links form a loop";
static const char *const CASCADE_SHORTER = "source already feeds a chain at least as long";
static const char *const CASCADE_TOO_LONG = "chain would exceed the device limit";
static const char *const ADDEND_OTHER_READER = "addend adder has another reader";
static const char *const ADDEND_READ_UNSIGNED = "link is read unsigned in addend grouping";
static const char *const ADDEND_RESULT_TOO_WIDE = "addend result is wider than the P port";
static const char *const ADDEND_WIRE_TOO_NARROW = "addend sum wire is too narrow";
static const char *const ADDEND_KEPT = "addend sum wire is marked keep";
static const char *const ADDEND_SUM_REGISTERED = "consumer registered the sum (PREG), and C is added before the register";

// A per-stage addend k beside a link: the one mode that can take one, and the
// mode that reads PCIN and C together.
static const char *const ADDEND_CONSUMER_MODE = "MULT_ADD_C";
static const char *const ADDEND_LINK_MODE = "MULT_ADD_C_CASC";

// The two numbers a mode multiplies. The pre-adder sums D with port A or B.
enum class ProductOperands { A_TIMES_B, PREADD_A_TIMES_B, PREADD_B_TIMES_A, PREADD_A_TIMES_A, PREADD_B_TIMES_B };

struct PRangeRow {
    ProductOperands operands;
    bool adds_c;
};

// What bounds the P of a cell in each mode with a numeric P range: its own
// product, plus its C operand when the mode adds one.
static const std::map<std::string, PRangeRow> P_RANGE_ROWS = {
  {"MULT", {ProductOperands::A_TIMES_B, false}},
  {"MULT_ADD_C", {ProductOperands::A_TIMES_B, true}},
  {"MULT_SUB_C", {ProductOperands::A_TIMES_B, true}},
  {"MULT_RSUB_C", {ProductOperands::A_TIMES_B, true}},
  {"PREADD_A_MULT_B", {ProductOperands::PREADD_A_TIMES_B, false}},
  {"PREADD_A_SUB_B", {ProductOperands::PREADD_A_TIMES_B, false}},
  {"PREADD_A_MULT_B_C", {ProductOperands::PREADD_A_TIMES_B, true}},
  {"PREADD_A_SUB_B_C", {ProductOperands::PREADD_A_TIMES_B, true}},
  {"PREADD_B_MULT_A", {ProductOperands::PREADD_B_TIMES_A, false}},
  {"PREADD_B_SUB_A", {ProductOperands::PREADD_B_TIMES_A, false}},
  {"PREADD_B_MULT_A_C", {ProductOperands::PREADD_B_TIMES_A, true}},
  {"PREADD_B_SUB_A_C", {ProductOperands::PREADD_B_TIMES_A, true}},
  {"XPATH_A", {ProductOperands::PREADD_A_TIMES_A, false}},
  {"XPATH_B", {ProductOperands::PREADD_B_TIMES_B, false}},
};

// Modes that add P back into their own sum. Only the 50-bit port bounds them.
static const std::set<std::string> ACCUMULATOR_MODES = {
  "MULT_ACC",      "MULT_ACC_C",      "MULT_ACC_SUB",      "MULT_ACC_RSUB",       "PREADD_A_MACC",     "PREADD_A_MACC_C",
  "PREADD_B_MACC", "PREADD_B_MACC_C", "PREADD_A_SUB_MACC", "PREADD_A_SUB_MACC_C", "PREADD_B_SUB_MACC", "PREADD_B_SUB_MACC_C",
};

// The range of the w1 + w2 bit wire that holds a signed w1 x w2 product: the
// most negative value it can hold, as a magnitude.
static uint64_t product_bound(int w1, int w2) { return uint64_t(1) << (w1 + w2 - 1); }

// The fewest bits whose signed range reaches `bound`, at most the P port: a
// 50-bit read is always exact, since PCIN and the fabric wire wrap alike.
// `bound` is never 0 here.
static int bits_for(uint64_t bound)
{
    int bits = 64 - __builtin_clzll(bound); // 2^n -> n + 1
    if (bound & (bound - 1))                // not a power of two: one bit more
        bits++;
    return std::min(bits, DSPV4_P_WIDTH);
}

// The pre-adder's result width, read from the cell: one bit more than the
// wider of D and the port the pre-adder adds to it.
static int preadd_width(SigMap &sigmap, RTLIL::Cell *cell, RTLIL::IdString port)
{
    return std::max(signed_width(sigmap(cell->getPort(ID(D)))), signed_width(sigmap(cell->getPort(port)))) + 1;
}

static uint64_t cell_product_bound(SigMap &sigmap, RTLIL::Cell *cell, ProductOperands operands)
{
    auto width = [&](RTLIL::IdString port) { return signed_width(sigmap(cell->getPort(port))); };
    switch (operands) {
    case ProductOperands::A_TIMES_B:
        return product_bound(width(ID::A), width(ID::B));
    case ProductOperands::PREADD_A_TIMES_B:
        return product_bound(preadd_width(sigmap, cell, ID::A), width(ID::B));
    case ProductOperands::PREADD_B_TIMES_A:
        return product_bound(preadd_width(sigmap, cell, ID::B), width(ID::A));
    case ProductOperands::PREADD_A_TIMES_A:
        return product_bound(preadd_width(sigmap, cell, ID::A), width(ID::A));
    case ProductOperands::PREADD_B_TIMES_B:
        return product_bound(preadd_width(sigmap, cell, ID::B), width(ID::B));
    }
    log_abort();
}

// One DSP's result feeding the next DSP's adder.
struct CascadeLink {
    RTLIL::Cell *source;
    RTLIL::Cell *consumer;
    // Width of the RTL wire that carries the source's result to the consumer.
    int sum_bits;
    // The mode the consumer had when the link was found.
    std::string consumer_mode;
    // Width of a per-stage addend on the link; 0 means none.
    int addend_bits = 0;
    // 0: no addend. 1: (a*b + prev) + k, a fabric $add reads the consumer's P.
    // 2: a*b + (prev + k), a fabric $add drives the consumer's C.
    int grouping = 0;
    // That $add, which the rewrite removes.
    RTLIL::Cell *addend_adder = nullptr;
    // Width of the RTL wire the rewrite removes: a*b + prev in grouping 1,
    // prev + k in grouping 2.
    int removed_bits = 0;
};

// Source P shifted right by 17 feeding a consumer's C: the PCIN>>17 path.
struct Pcin17Link {
    RTLIL::Cell *source;
    RTLIL::Cell *consumer;
    std::string consumer_mode;
};

// One thing that reads a cell's output: a cell's port, or a module output
// (cell is nullptr, port is the output wire's name).
struct Reader {
    RTLIL::Cell *cell;
    RTLIL::IdString port;
};

// Who reads each bit and which bits are marked keep, as of when it was built.
// Build a new one after anything that changes a cell's ports.
struct ModuleNets {
    struct Entry {
        int order; // the reader's place in the module's cell, then output order
        Reader reader;
    };
    dict<SigBit, std::vector<Entry>> readers_at;
    pool<SigBit> kept_bits;

    ModuleNets(RTLIL::Module *module, SigMap &sigmap)
    {
        int order = 0;
        for (auto cell : module->cells())
            for (auto &conn : cell->connections()) {
                note_reader(sigmap(conn.second), {cell, conn.first}, order);
                order++;
            }
        for (auto wire : module->wires()) {
            if (wire->port_output) {
                note_reader(sigmap(wire), {nullptr, wire->name}, order);
                order++;
            }
            if (wire->get_bool_attribute(ID::keep))
                for (auto bit : sigmap(wire))
                    if (bit.wire != nullptr)
                        kept_bits.insert(bit);
        }
    }

    // True when a wire marked keep holds a bit of the net.
    bool net_is_kept(SigMap &sigmap, const SigSpec &net) const
    {
        for (auto bit : sigmap(net))
            if (bit.wire != nullptr && kept_bits.count(bit))
                return true;
        return false;
    }

    // True when a wire marked keep holds a bit of the source's P: that wire
    // must keep the sum before the register.
    bool p_is_kept(SigMap &sigmap, RTLIL::Cell *source) const { return net_is_kept(sigmap, source->getPort(ID(P))); }

    // Everything that reads a cell's output port: each cell port that holds one
    // of its bits, and each module output that does. The port itself is not.
    std::vector<Reader> readers_of(SigMap &sigmap, RTLIL::Cell *driver, RTLIL::IdString output) const
    {
        std::vector<const Entry *> found;
        for (auto bit : sigmap(driver->getPort(output))) {
            auto at_bit = readers_at.find(bit);
            if (bit.wire == nullptr || at_bit == readers_at.end())
                continue;
            for (auto &entry : at_bit->second)
                if (!(entry.reader.cell == driver && entry.reader.port == output))
                    found.push_back(&entry);
        }
        std::sort(found.begin(), found.end(), [](const Entry *x, const Entry *y) { return x->order < y->order; });
        std::vector<Reader> readers;
        int last_order = -1;
        for (auto entry : found)
            if (entry->order != last_order) {
                readers.push_back(entry->reader);
                last_order = entry->order;
            }
        return readers;
    }

  private:
    void note_reader(const SigSpec &bits, Reader reader, int order)
    {
        for (auto bit : bits)
            if (bit.wire != nullptr)
                readers_at[bit].push_back({order, reader});
    }
};

// How `read` holds `wire`: `bits` low bits are `wire`'s, bit 0 on bit 0, and
// above them come copies of the top one, constant zeros, or something else.
enum class Extension { SIGN, ZERO, OTHER };
struct AlignedRead {
    int bits;
    Extension extension;
};

static AlignedRead aligned_read(const SigSpec &read, const SigSpec &wire)
{
    int aligned = 0;
    while (aligned < GetSize(read) && aligned < GetSize(wire) && read[aligned] == wire[aligned])
        aligned++;
    if (aligned == 0)
        return {0, Extension::OTHER};
    bool sign_extended = true, zero_extended = true;
    for (int i = aligned; i < GetSize(read); i++) {
        sign_extended = sign_extended && read[i] == read[aligned - 1];
        zero_extended = zero_extended && read[i] == State::S0;
    }
    if (sign_extended)
        return {aligned, Extension::SIGN};
    return {aligned, zero_extended ? Extension::ZERO : Extension::OTHER};
}

// True if `c` reads `p` shifted right by 17 bits, sign-extended above.
// c[n] == p[n+17] for all n that have a corresponding p[n+17], and
// the bits of c above that range are all copies of the top aligned bit.
static bool is_pcin17_read(const SigSpec &c, const SigSpec &p)
{
    if (GetSize(p) <= 17)
        return false;
    SigSpec shifted = p.extract(17, GetSize(p) - 17);
    AlignedRead r = aligned_read(c, shifted);
    return r.bits > 0 && r.extension == Extension::SIGN;
}

struct QlDspV4Pass : public Pass {

    QlDspV4Pass() : Pass("ql_dspv4", "Infer QL_DSP4 cells from generic RTL") {}

    void help() override
    {
        log("\n");
        log("    ql_dspv4 [options] [selection]\n");
        log("\n");
        log("Infers QL_DSP4 cells from multiply, multiply-add and accumulate\n");
        log("idioms. The cell is emitted with its control word already set;\n");
        log("dsp4_logical_map.v lowers it into the dsp4_logical leaves.\n");
        log("\n");
        log("Multiplies this pass cannot place are left as $mul and reported\n");
        log("rather than silently dropped. synth_quicklogic -dspv4 then splits\n");
        log("anything wider than 32x18 with mul2dsp.v and runs this pass again,\n");
        log("so a wide multiply reaches several DSPs instead of fabric.\n");
        log("\n");
        log("    -verbose\n");
        log("        Report each inferred cell. Use -debug as well for the\n");
        log("        shapes that were not fused and why.\n");
        log("\n");
        log("    -chain_max <number>\n");
        log("        The most DSPs one PCIN chain may hold, counting the cells\n");
        log("        joined by PCIN>>17 links too. 0 and 1 make no plain PCIN\n");
        log("        link, and 0 is the default. PCIN>>17 links are still made\n");
        log("        then, at most two DSPs per chain; -no_pcin17 turns them off.\n");
        log("\n");
        log("    -no_pcin17\n");
        log("        Do not make PCIN>>17 links for wide multiply pieces.\n");
        log("        On by default.\n");
        log("    -owner_names\n");
        log("        name each QL_DSP4 inside the RTL instance of its multiply and carry\n");
        log("        the multiply's ql_owner (synth_quicklogic -owner_table).\n");
        log("\n");
    }

    bool replace_existing_pass() const override { return true; }

    // absorbed_regs belongs here too: the flow calls this pass twice (once at
    // native width, once on the pieces mul2dsp split out), and Pass::clear_flags
    // is the only thing that runs between them. Left out, the second call
    // reported the first call's register absorption on top of its own.
    void clear_flags() override
    {
        verbose = false;
        // The option must be given on every call.
        chain_max = 0;
        owner_names = false;
        left_soft = 0;
        absorbed_regs = 0;
        absorb_stall.clear();
        leftover_stall.clear();
        stall_counted.clear();
        output_reg_stall.clear();
        mode_count.clear();
        emitted_this_run.clear();
        result_bits_of.clear();
        mode_name_of.clear();
        finder_refused.clear();
        cascade_stall.clear();
        grouping_declined.clear();
        registers_moved = 0;
        register_not_moved.clear();
        links_made = 0;
        chains_made = 0;
        longest_chain = 0;
        absorb_end_none = 0;
        absorb_end_exhausted = 0;
        shared_replicated = 0;
        shared_dropped = 0;
        acc_merged = 0;
        coef_refolded = 0;
        pcin17 = true;
        pcin17_links_made = 0;
        pcout_in_use.clear();
    }

    void execute(std::vector<std::string> a_Args, RTLIL::Design *a_Design) override
    {
        log_header(a_Design, "Executing QL_DSPV4 pass.\n");

        size_t argidx;
        for (argidx = 1; argidx < a_Args.size(); argidx++) {
            if (a_Args[argidx] == "-verbose") {
                verbose = true;
                continue;
            }
            if (a_Args[argidx] == "-chain_max" && argidx + 1 < a_Args.size()) {
                chain_max = parse_chain_max(a_Args[++argidx]);
                continue;
            }
            if (a_Args[argidx] == "-no_pcin17") {
                pcin17 = false;
                continue;
            }
            if (a_Args[argidx] == "-owner_names") {
                owner_names = true;
                continue;
            }
            break;
        }
        extra_args(a_Args, argidx, a_Design);

        // T2.3 matches; T2.4 classifies and emits.
        int total = 0;
        for (auto module : a_Design->selected_modules()) {
            // The order the matcher visits cells decides which multiply takes a
            // register. Yosys 0.70 no longer sorts cells by name, so sort here.
            module->sort();
            // Duplicate accumulator loops go first. Two accumulators over one
            // product give it two readers and the fan-out guards then refuse
            // both, so the shape has to be gone before anything is matched --
            // there is nothing to repair afterwards.
            acc_merged += merge_accumulators(module);
            // Then put back any power of two wreduce took out of a constant
            // coefficient. It leaves the product sitting k bits up inside the
            // adder's operand, which the `add` match cannot see at all -- so
            // this too has to happen before anything is st.
            coef_refolded += refold_shifted_coefficients(module);
            // `optional` makes pmgen enumerate both branches, so one $mul is
            // offered twice -- once with the adder and once bare. Emitting on
            // the first (larger) match and calling pm.autoremove() on the $mul
            // takes it out of the matcher, so the bare match never arrives.
            //
            // When the larger shape is refused -- an accumulator whose reset
            // value the DSP cannot express, say -- nothing is removed, and the
            // bare match then arrives and is emitted. That fallback is
            // deliberate: the multiply still gets a DSP and only the part that
            // cannot be expressed stays in soft logic.
            index_module(module);
            // Scoped so the matcher's destructor -- which is what actually
            // performs the deferred autoremove -- has run before the survivors
            // are counted below.
            {
                ql_dspv4_pm pm(module, module->selected_cells());
                pm.ud_ql_dspv4.note_refusal = [&](RTLIL::Cell *cell, std::string reason) { refuse(cell, reason); };
                pm.ud_ql_dspv4.note_register_refusal = [&](RTLIL::Cell *cell, std::string reason) { refuse_register(cell, reason); };
                pm.ud_ql_dspv4.offer_refused = [&]() { return offer_refused(pm.st_ql_dspv4); };
                pm.ud_ql_dspv4.absorbed = &absorbed;
                pm.run_ql_dspv4([&]() {
                    if (emit(pm, module))
                        total++;
                });
            }
            for (auto ff : pending_removal)
                module->remove(ff);
            pending_removal.clear();

            // Copied operand flops (see claim()) were deliberately left
            // standing. Any whose readers were all absorbed is now dead. Users
            // are recounted from scratch: bit_users was indexed before the
            // rewiring, so it still shows the multiplies that are now DSPs.
            if (!shared_claimed.empty()) {
                int copied = GetSize(shared_claimed), dropped = 0;
                // To a fixpoint: a two-stage chain drops its stage-1 flop only
                // once stage 0 is gone, since stage 0 was its only reader. One
                // pass left the deeper flop standing.
                bool again = true;
                while (again) {
                    again = false;
                    dict<SigBit, int> live;
                    SigMap sm(module);
                    for (auto cell : module->cells())
                        for (auto &conn : cell->connections())
                            if (!cell->output(conn.first))
                                for (auto bit : sm(conn.second))
                                    live[bit]++;
                    for (auto wire : module->wires())
                        if (wire->port_output)
                            for (auto bit : sm(wire))
                                live[bit]++;
                    for (auto it = shared_claimed.begin(); it != shared_claimed.end();) {
                        RTLIL::Cell *ff = *it;
                        bool read = false;
                        for (auto bit : sm(ff->getPort(ID::Q)))
                            if (live.count(bit) && live.at(bit) > 0) {
                                read = true;
                                break;
                            }
                        if (read) {
                            ++it;
                            continue;
                        }
                        it = shared_claimed.erase(it);
                        module->remove(ff);
                        dropped++;
                        again = true;
                    }
                }
                log_debug("  copied %d shared operand flop(s); %d became userless "
                          "and were dropped\n",
                          copied, dropped);
                shared_replicated += copied;
                shared_dropped += dropped;
            }
            shared_claimed.clear();

            // Only now: every flop a cell absorbed is out of the netlist.
            dict<RTLIL::Cell *, int> plain_chain_cells;
            if (chain_max >= 2) {
                SigMap sigmap(module);
                std::vector<CascadeLink> links = find_links(module, sigmap);
                move_link_registers(module, sigmap, links);
                sigmap.set(module); // a removed fabric copy left a connect() behind
                drop_registered_links(links);
                drop_narrow_links(sigmap, links);
                break_loops(sigmap, links);
                one_consumer_per_source(links);
                limit_chain_length(links);
                plain_chain_cells = chain_cells_by_head(links);
                links_made += GetSize(links);
                chains_made += GetSize(heads_of(links));
                longest_chain = std::max(longest_chain, longest_chain_in(links));
                for (const CascadeLink &link : links)
                    make_link(module, sigmap, link);
            }
            if (pcin17 && !emitted_this_run.empty()) {
                SigMap sigmap(module);
                std::vector<Pcin17Link> links = find_pcin17_links(module, sigmap, plain_chain_cells);
                pcin17_links_made += GetSize(links);
                for (const Pcin17Link &link : links)
                    make_pcin17_link(module, link);
            }

            // IN-7 for the P bank: name every result register that ended up in
            // fabric. Counted from the survivors for the same reason as the
            // multiplies below, and because one DSP's refused result register
            // is often the next DSP's operand register -- absorbed after all,
            // by the cell downstream.
            for (auto cell : module->cells()) {
                auto it = refused_output_reg.find(cell);
                if (it == refused_output_reg.end())
                    continue;
                std::string reason = it->second;
                // A register with a blocker of its own keeps it; only the generic
                // reason gives way to the AD register the cell took instead.
                if (reason == NOT_OFFERED && ad_rival.count(cell) && ad_reg_taken.count(ad_rival.at(cell)))
                    reason = "the cell took a pre-adder output register instead";
                output_reg_stall[reason]++;
                log_debug("  %s.%s: output register left in fabric -- %s\n", log_id(module), log_id(cell), reason.c_str());
            }
            refused_output_reg.clear();
            ad_reg_taken.clear();
            ad_rival.clear();
            for (auto cell : module->cells()) {
                auto it = refused_cell.find(cell);
                if (it != refused_cell.end())
                    leftover_stall[it->second]++;
                else if (cell->type == ID($mul))
                    leftover_stall["multiply: left soft with no reason recorded"]++;
            }
            refused_cell.clear();

            // IN-7: name every multiply that ended up in fabric.
            //
            // Counted from the survivors rather than from refusals. A refusal
            // usually means "this SHAPE does not fit", and the matcher then
            // offers a smaller one that does -- so counting refusals reported
            // multiplies as soft that are sitting in a DSP. It also
            // double-counted, because `optional` offers one multiply once per
            // combination of the optional matches.
            //
            // A $mul still standing here is the real thing: every absorbed one
            // was autoremoved above.
            for (auto cell : module->cells())
                if (cell->type == ID($mul)) {
                    left_soft++;
                    log_debug("  %s.%s: left soft\n", log_id(module), log_id(cell));
                }
        }
        log("ql_dspv4: inferred %d QL_DSP4 cell(s), %d register "
            "stage(s) absorbed, %d multiply idiom(s) left soft.\n",
            total, absorbed_regs, left_soft);
        if (!mode_count.empty()) {
            // Most used first, so a one-DSP design reads as a single name.
            std::vector<std::pair<int, std::string>> by_use;
            for (auto &it : mode_count)
                by_use.push_back({it.second, it.first});
            std::sort(by_use.rbegin(), by_use.rend());
            std::string modes;
            for (auto &it : by_use)
                modes += stringf("%s%s x%d", modes.empty() ? "" : ", ", it.second.c_str(), it.first);
            log("ql_dspv4: modes inferred: %s\n", modes.c_str());
        }
        // A call that made no cell has nothing to report: the flow calls the pass
        // twice, and an empty second line would hide the first.
        if (chain_max >= 2 && !emitted_this_run.empty())
            log_cascade_report();
        if (pcin17 && pcin17_links_made > 0)
            log("ql_dspv4: cascade: %d PCIN>>17 link(s)\n", pcin17_links_made);
        if (!absorb_stall.empty()) {
            // Ranked, because the top line is the one worth acting on.
            std::vector<std::pair<int, std::string>> ranked;
            for (auto &it : absorb_stall)
                ranked.push_back({it.second, it.first});
            std::sort(ranked.rbegin(), ranked.rend());
            log("ql_dspv4: operand-register absorption stalled:\n");
            for (auto &r : ranked)
                log("  %8d x  %s\n", r.first, r.second.c_str());
        }
        if (!output_reg_stall.empty()) {
            std::vector<std::pair<int, std::string>> ranked;
            for (auto &it : output_reg_stall)
                ranked.push_back({it.second, it.first});
            std::sort(ranked.rbegin(), ranked.rend());
            log("ql_dspv4: output register(s) left in fabric on a DSP result:\n");
            for (auto &r : ranked)
                log("  %8d x  %s\n", r.first, r.second.c_str());
        }
        if (!leftover_stall.empty()) {
            std::vector<std::pair<int, std::string>> ranked;
            for (auto &it : leftover_stall)
                ranked.push_back({it.second, it.first});
            std::sort(ranked.rbegin(), ranked.rend());
            log("ql_dspv4: cell(s) left in fabric beside a DSP, and why:\n");
            for (auto &r : ranked)
                log("  %8d x  %s\n", r.first, r.second.c_str());
        }
        if (shared_replicated)
            log("ql_dspv4: %d shared operand register(s) copied into a bank rather "
                "than moved; %d became userless and left fabric entirely.\n",
                shared_replicated, shared_dropped);
        if (acc_merged)
            log("ql_dspv4: %d duplicate accumulator loop(s) merged into a register "
                "with the same clock, reset and next state.\n",
                acc_merged);
        if (coef_refolded)
            log("ql_dspv4: %d constant coefficient(s) widened to put the product "
                "back in the low bits of the adder's operand.\n",
                coef_refolded);
        if (absorb_end_none || absorb_end_exhausted)
            log("ql_dspv4: operand-register walks that ended with nothing left to "
                "take (not stalls): %d with no register on the operand, %d having "
                "absorbed every stage present.\n",
                absorb_end_none, absorb_end_exhausted);
    }

    // The chain report: the links made, the registers step 0 moved or kept, and
    // every refused link, the finder's among them, by reason.
    void log_cascade_report()
    {
        for (auto &it : finder_refused)
            cascade_stall[it.second]++;
        log("ql_dspv4: cascade: %d PCIN link(s) in %d chain(s), longest plain chain %d (limit %d)\n", links_made, chains_made, longest_chain,
            chain_max);
        if (registers_moved > 0)
            log("ql_dspv4: cascade: %d link register(s) moved to the source's PREG\n", registers_moved);
        if (!register_not_moved.empty()) {
            log("ql_dspv4: link registers not moved:\n");
            log_ranked(register_not_moved);
        }
        if (!cascade_stall.empty()) {
            log("ql_dspv4: cascade links refused:\n");
            log_ranked(cascade_stall);
        }
        if (verbose && !grouping_declined.empty()) {
            log("ql_dspv4: addend groupings declined:\n");
            log_ranked(grouping_declined);
        }
    }

    // Larger count first; of equal counts, the reason that sorts later first.
    static void log_ranked(const dict<std::string, int> &reasons)
    {
        std::vector<std::pair<int, std::string>> ranked;
        for (auto &it : reasons)
            ranked.push_back({it.second, it.first});
        std::sort(ranked.rbegin(), ranked.rend());
        for (auto &r : ranked)
            log("  %8d x  %s\n", r.first, r.second.c_str());
    }

    // Map a matched shape to a mode name, or nullptr if this shape has no
    // multiply-form control word and must stay soft.
    const char *classify(ql_dspv4_pm &pm, bool feedback, std::string &why)
    {
        auto &st = pm.st_ql_dspv4;
        if (st.add == nullptr)
            return "MULT";
        if (feedback) {
            // The adder's other operand is the flop's own output, so this is an
            // accumulator rather than an add of an external value.
            if (st.add_is_sub) {
                if (st.acc != nullptr) {
                    why = "accumulate with a subtract and a C term has no "
                          "control word";
                    return nullptr;
                }
                // Operand order picks the ALU direction over MULT_ACC's
                // operand muxes: out - a*b is P - A*B, the subtract;
                // a*b - out is A*B - P, the reverse-subtract, which
                // dspv4_apply_mode ties CIN high for.
                return st.add_mul_port == ID(B) ? "MULT_ACC_SUB" : "MULT_ACC_RSUB";
            }
            // Two adders: one took C and the other the feedback, in either
            // order, so the DSP computes A*B + P + C in one cell.
            return st.acc != nullptr ? "MULT_ACC_C" : "MULT_ACC";
        }
        if (!st.add_is_sub)
            return "MULT_ADD_C";
        // Operand order picks the ALU direction, nothing more: C - A*B is the
        // subtract, A*B - C the reverse-subtract. The latter is only right with
        // CIN=1, which dspv4_apply_mode ties off.
        return st.add_mul_port == ID(B) ? "MULT_SUB_C" : "MULT_RSUB_C";
    }

    // Every C operand of this module that reads another emitted cell's P, bit 0
    // on bit 0 and sign-extended above: directly, or through a fabric $add that
    // also adds k (grouping 2). A zero-extended read goes to finder_refused. Any
    // other read of a P is not a link and is not recorded. Then a $add on a
    // plain link's consumer's P is tried as grouping 1.
    std::vector<CascadeLink> find_links(RTLIL::Module *module, SigMap &sigmap)
    {
        std::vector<RTLIL::Cell *> cells;
        for (auto cell : module->cells())
            if (emitted_this_run.count(cell))
                cells.push_back(cell);

        dict<SigBit, RTLIL::Cell *> driver_of_bit_0;
        for (auto cell : cells) {
            SigBit bit = sigmap(cell->getPort(ID(P)))[0];
            if (bit.wire != nullptr)
                driver_of_bit_0[bit] = cell;
        }
        dict<SigBit, RTLIL::Cell *> adder_of_bit_0;
        for (auto cell : module->cells())
            if (is_foldable_add(cell)) {
                SigBit bit = sigmap(cell->getPort(ID::Y))[0];
                if (bit.wire != nullptr)
                    adder_of_bit_0[bit] = cell;
            }

        std::vector<CascadeLink> links;
        pool<RTLIL::Cell *> claimed_adders;
        const ModuleNets nets(module, sigmap);
        for (auto consumer : cells) {
            const std::string &mode = mode_name_of.at(consumer);
            if (!CASCADE_WORD.count(mode) || !consumer->hasPort(ID(C)))
                continue;
            SigSpec c = sigmap(consumer->getPort(ID(C)));
            auto driver = driver_of_bit_0.find(c[0]);
            if (driver != driver_of_bit_0.end()) {
                find_plain_link(module, sigmap, consumer, driver->second, c, links);
                continue;
            }
            auto adder = adder_of_bit_0.find(c[0]);
            if (adder != adder_of_bit_0.end() && mode == ADDEND_CONSUMER_MODE)
                find_grouping_2(module, sigmap, nets, consumer, adder->second, c, driver_of_bit_0, links, claimed_adders);
        }
        find_grouping_1(sigmap, nets, links, claimed_adders);
        return links;
    }

    // A C that reads the source's P itself.
    void find_plain_link(RTLIL::Module *module, SigMap &sigmap, RTLIL::Cell *consumer, RTLIL::Cell *source, const SigSpec &c,
                         std::vector<CascadeLink> &links)
    {
        AlignedRead read = aligned_read(c, sigmap(source->getPort(ID(P))));
        CascadeLink link;
        link.source = source;
        link.consumer = consumer;
        link.sum_bits = read.bits;
        link.consumer_mode = mode_name_of.at(consumer);
        if (read.extension == Extension::SIGN) {
            if (verbose)
                log("  cascade candidate: %s.%s -> %s (%d-bit sum)\n", log_id(module), log_id(source), log_id(consumer), read.bits);
            links.push_back(link);
        } else if (read.extension == Extension::ZERO)
            refuse_in_finder(link, CASCADE_READ_UNSIGNED);
    }

    // An $add the addend folds may index bit 0 of: A, B and Y all have bits.
    static bool is_foldable_add(RTLIL::Cell *cell)
    {
        return cell->type == ID($add) && !cell->getPort(ID::A).empty() && !cell->getPort(ID::B).empty() && !cell->getPort(ID::Y).empty();
    }

    void refuse_in_finder(const CascadeLink &link, const std::string &reason)
    {
        log_refused_link(link, reason);
        finder_refused.push_back({link, reason});
    }

    void log_refused_link(const CascadeLink &link, const std::string &reason)
    {
        if (verbose)
            log("  cascade link refused: %s.%s -> %s: %s\n", log_id(link.source->module), log_id(link.source), log_id(link.consumer), reason.c_str());
    }

    // Count one refused link under its reason. The caller takes it out of the
    // candidate list.
    void refuse_link(const CascadeLink &link, const std::string &reason)
    {
        cascade_stall[reason]++;
        log_refused_link(link, reason);
    }

    static void remove_links(std::vector<CascadeLink> &links, const pool<const CascadeLink *> &refused)
    {
        links.erase(std::remove_if(links.begin(), links.end(), [&](const CascadeLink &link) { return refused.count(&link) != 0; }), links.end());
    }

    // Step 0: move a source's link register from its consumers' C banks into
    // its own P bank, when every check passes. A register that stays is
    // refused by rule 1's CREG check.
    void move_link_registers(RTLIL::Module *module, SigMap &sigmap, const std::vector<CascadeLink> &links)
    {
        dict<RTLIL::Cell *, std::vector<const CascadeLink *>> registered_links_of;
        for (const CascadeLink &link : links)
            if (link.consumer->getParam(ID(CREG)).as_bool())
                registered_links_of[link.source].push_back(&link);
        dict<SigBit, RTLIL::Cell *> not_driving = not_cells_by_output(module, sigmap);
        ModuleNets nets(module, sigmap);
        for (auto &it : registered_links_of) {
            RTLIL::Cell *source = it.first;
            std::vector<RTLIL::Cell *> fabric_copies;
            std::string reason = why_register_stays(nets, sigmap, not_driving, source, it.second, fabric_copies);
            if (!reason.empty()) {
                register_not_moved[reason] += GetSize(it.second);
                if (verbose)
                    log("  cascade: register into %s.%s not moved: %s\n", log_id(module), log_id(source), reason.c_str());
                continue;
            }
            move_register(source, it.second);
            if (verbose)
                log("  cascade: register into %s.%s moved\n", log_id(module), log_id(source));
            for (auto flop : fabric_copies)
                remove_fabric_copy(module, flop);
            registers_moved++;
            nets = ModuleNets(module, sigmap);
        }
    }

    // The first of step 0's checks that fails, or "" when all pass. Each
    // check returns on its own line.
    std::string why_register_stays(const ModuleNets &nets, SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, RTLIL::Cell *source,
                                   const std::vector<const CascadeLink *> &registered, std::vector<RTLIL::Cell *> &fabric_copies)
    {
        RTLIL::Cell *first = registered[0]->consumer;
        if (source->getParam(ID(PREG)).as_bool())
            return "the source already has a P register";
        if (nets.p_is_kept(sigmap, source))
            return "the source's P is marked keep";
        pool<RTLIL::Cell *> registered_consumers;
        for (auto link : registered)
            registered_consumers.insert(link->consumer);
        for (auto &reader : nets.readers_of(sigmap, source, ID(P))) {
            if (reader.port == ID(C) && registered_consumers.count(reader.cell))
                continue;
            if (reader.cell != nullptr && reader.port == ID::D && is_matcher_flop(reader.cell)) {
                fabric_copies.push_back(reader.cell); // decided below, once the consumers agree
                continue;
            }
            return "the source's P has another reader";
        }
        for (auto link : registered)
            if (!same_c_register(sigmap, not_driving, first, link->consumer))
                return "the source's readers register it differently (different CLK, CEC, or RSTN)";
        for (auto flop : fabric_copies)
            if (!is_copy_of_c_register(sigmap, not_driving, flop, source, first))
                return "the source's P has another reader";
        if (source->hasPort(ID(CLK)) && sigmap(source->getPort(ID(CLK))) != sigmap(first->getPort(ID(CLK))))
            return "the source is on another clock";
        if (enables_after_move(sigmap, not_driving, source, first) > DSPV4_MAX_CE_SIGNALS)
            return stringf("the source would need more than %d distinct clock enables", DSPV4_MAX_CE_SIGNALS);
        return "";
    }

    // The distinct clock enables on the source's CE pins once its P bank takes
    // the consumer's CEC. A tied pin needs no signal.
    static int enables_after_move(SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, RTLIL::Cell *source, RTLIL::Cell *consumer)
    {
        std::vector<std::pair<bool, SigSpec>> enables;
        auto note = [&](RTLIL::Cell *cell, RTLIL::IdString pin) {
            if (sigmap(cell->getPort(pin)).is_fully_const())
                return;
            auto written = as_written(sigmap, not_driving, cell, pin);
            if (std::find(enables.begin(), enables.end(), written) == enables.end())
                enables.push_back(written);
        };
        for (auto pin : {ID(CEA), ID(CEB), ID(CEC), ID(CED)})
            note(source, pin);
        note(consumer, ID(CEC));
        return GetSize(enables);
    }

    // The output of each one-bit $not, after sigmap.
    static dict<SigBit, RTLIL::Cell *> not_cells_by_output(RTLIL::Module *module, SigMap &sigmap)
    {
        dict<SigBit, RTLIL::Cell *> not_driving;
        for (auto cell : module->cells())
            if (cell->type == ID($not) && GetSize(cell->getPort(ID::Y)) == 1)
                not_driving[sigmap(cell->getPort(ID::Y))[0]] = cell;
        return not_driving;
    }

    // A net as the RTL wrote it. The pass puts one $not of its own in front of
    // an active-low enable or an active-high reset, so look through it.
    static std::pair<bool, SigSpec> net_as_written(SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, const SigSpec &raw)
    {
        SigSpec net = sigmap(raw);
        if (GetSize(net) == 1 && not_driving.count(net[0]))
            return {true, sigmap(not_driving.at(net[0])->getPort(ID::A))};
        return {false, net};
    }

    static std::pair<bool, SigSpec> as_written(SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, RTLIL::Cell *cell,
                                               RTLIL::IdString port)
    {
        return net_as_written(sigmap, not_driving, cell->getPort(port));
    }

    // Two consumers' C registers are one register: one clock, and one enable
    // and one reset as the RTL wrote them.
    static bool same_c_register(SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, RTLIL::Cell *x, RTLIL::Cell *y)
    {
        return sigmap(x->getPort(ID(CLK))) == sigmap(y->getPort(ID(CLK))) &&
               as_written(sigmap, not_driving, x, ID(CEC)) == as_written(sigmap, not_driving, y, ID(CEC)) &&
               as_written(sigmap, not_driving, x, ID(RSTN)) == as_written(sigmap, not_driving, y, ID(RSTN));
    }

    // The flop types the matcher takes into a register bank.
    static bool is_matcher_flop(RTLIL::Cell *cell) { return cell->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe)); }

    // A flop's enable or reset as a DSP port would carry it, in as_written()'s
    // form. `inverted_at_dsp`: the DSP port holds the inverse of the flop's
    // net. A flop with no such port matches the DSP's constant 1.
    static std::pair<bool, SigSpec> flop_control_as_written(SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, RTLIL::Cell *flop,
                                                            RTLIL::IdString port, bool inverted_at_dsp)
    {
        if (!flop->hasPort(port))
            return {false, SigSpec(State::S1)};
        auto written = net_as_written(sigmap, not_driving, flop->getPort(port));
        return {written.first != inverted_at_dsp, written.second};
    }

    // True when `flop` is a copy of `consumer`'s C register that the source's
    // P bank can stand for: the matcher's own rules for a P register, D from
    // the source's P, and the same clock, enable and reset.
    static bool is_copy_of_c_register(SigMap &sigmap, const dict<SigBit, RTLIL::Cell *> &not_driving, RTLIL::Cell *flop, RTLIL::Cell *source,
                                      RTLIL::Cell *consumer)
    {
        if (!flop->getParam(ID(CLK_POLARITY)).as_bool())
            return false;
        if (dspv4_flop_attrs_block(flop))
            return false;
        if (flop->hasPort(ID(SRST)) && !flop->getParam(ID(SRST_VALUE)).is_fully_zero())
            return false;
        pool<SigBit> p_bits;
        for (auto bit : sigmap(source->getPort(ID(P))))
            p_bits.insert(bit);
        for (auto bit : sigmap(flop->getPort(ID::D)))
            if (bit.wire == nullptr || !p_bits.count(bit))
                return false;
        bool enable_inverted = flop->hasPort(ID::EN) && !flop->getParam(ID(EN_POLARITY)).as_bool();
        bool reset_inverted = flop->hasPort(ID(SRST)) && flop->getParam(ID(SRST_POLARITY)).as_bool();
        return sigmap(flop->getPort(ID::CLK)) == sigmap(consumer->getPort(ID(CLK))) &&
               flop_control_as_written(sigmap, not_driving, flop, ID::EN, enable_inverted) == as_written(sigmap, not_driving, consumer, ID(CEC)) &&
               flop_control_as_written(sigmap, not_driving, flop, ID(SRST), reset_inverted) == as_written(sigmap, not_driving, consumer, ID(RSTN));
    }

    // The source's P bank takes the consumers' C register, with its clock,
    // enable and reset. Each consumer keeps its CLK and RSTN for its other banks.
    static void move_register(RTLIL::Cell *source, const std::vector<const CascadeLink *> &registered)
    {
        RTLIL::Cell *first = registered[0]->consumer;
        source->setParam(ID(PREG), RTLIL::Const(1, 1));
        source->setPort(ID(CLK), first->getPort(ID(CLK)));
        source->setPort(ID(CEP), first->getPort(ID(CEC)));
        source->setPort(ID(ACCRSTN), first->getPort(ID(RSTN)));
        for (auto link : registered) {
            link->consumer->setParam(ID(CREG), RTLIL::Const(0, 1));
            link->consumer->setPort(ID(CEC), SigSpec(State::S1));
        }
    }

    // The flop's D is the source's P, which is registered now, so each Q bit
    // becomes the D bit it used to register.
    void remove_fabric_copy(RTLIL::Module *module, RTLIL::Cell *flop)
    {
        if (verbose)
            log("  cascade: fabric copy %s of the link register removed\n", log_id(flop));
        RTLIL::SigSpec q = flop->getPort(ID::Q), d = flop->getPort(ID::D);
        module->remove(flop);
        module->connect(q, d);
    }

    // Rule 1, first check: PCIN has no register, so a link the consumer
    // registered stays on C.
    void drop_registered_links(std::vector<CascadeLink> &links)
    {
        pool<const CascadeLink *> registered;
        for (const CascadeLink &link : links)
            if (link.consumer->getParam(ID(CREG)).as_bool()) {
                refuse_link(link, CASCADE_REGISTERED);
                registered.insert(&link);
            }
        remove_links(links, registered);
    }

    // The sources that are no link's consumer.
    static pool<RTLIL::Cell *> heads_of(const std::vector<CascadeLink> &links)
    {
        pool<RTLIL::Cell *> consumers, heads;
        for (const CascadeLink &link : links)
            consumers.insert(link.consumer);
        for (const CascadeLink &link : links)
            if (!consumers.count(link.source))
                heads.insert(link.source);
        return heads;
    }

    // The links reachable from a head, each after the link into its source;
    // from the heads in `starts` only, when it is given. A loop has no head,
    // so its links are not in the list.
    static std::vector<CascadeLink *> links_from_heads(std::vector<CascadeLink> &links, const pool<RTLIL::Cell *> *starts)
    {
        pool<RTLIL::Cell *> heads = heads_of(links);
        dict<RTLIL::Cell *, std::vector<CascadeLink *>> links_out_of;
        for (CascadeLink &link : links)
            links_out_of[link.source].push_back(&link);
        std::vector<RTLIL::Cell *> cells;
        pool<RTLIL::Cell *> added;
        for (const CascadeLink &link : links)
            if (heads.count(link.source) && (starts == nullptr || starts->count(link.source)) && added.insert(link.source).second)
                cells.push_back(link.source);
        // A consumer has one link into it, so each cell is added once.
        std::vector<CascadeLink *> order;
        for (size_t i = 0; i < cells.size(); i++) {
            auto out = links_out_of.find(cells[i]);
            if (out == links_out_of.end())
                continue;
            for (CascadeLink *link : out->second) {
                order.push_back(link);
                cells.push_back(link->consumer);
            }
        }
        return order;
    }

    // Rule 1, second check, down each chain from its head. A link stays on C
    // when its RTL sum is too narrow for the source's P range and the consumer
    // keeps more bits than it reads. A link with an addend also needs the wire
    // its fold removes to have held its partial sum: in grouping 2 the link
    // stays on C, in grouping 1 only the fold is declined.
    void drop_narrow_links(SigMap &sigmap, std::vector<CascadeLink> &links, const pool<RTLIL::Cell *> *starts = nullptr)
    {
        pool<const CascadeLink *> refused;
        // Set for a consumer when its link passes. A source with no entry is a
        // head, or sits below a refused link: its own C wire bounds it.
        dict<RTLIL::Cell *, uint64_t> range_of;
        dict<RTLIL::Cell *, bool> full_port_of;
        for (CascadeLink *link : links_from_heads(links, starts)) {
            RTLIL::Cell *source = link->source;
            bool is_full_port = full_port_of.count(source) ? full_port_of.at(source) : p_range_is_full_port(source, nullptr, false);
            uint64_t range = range_of.count(source) ? range_of.at(source) : p_range(sigmap, source, nullptr, 0);
            int need = is_full_port ? DSPV4_P_WIDTH : bits_for(range);
            bool sum_holds_range = link->sum_bits >= need;
            bool keeps_no_more_than_read = result_bits_of.at(link->consumer) <= link->sum_bits;
            if (!sum_holds_range && !keeps_no_more_than_read) {
                refuse_link(*link, has_p_range_formula(source) ? CASCADE_TOO_NARROW : CASCADE_NO_FORMULA);
                refused.insert(link);
                continue;
            }
            if (link->grouping != 0 && !removed_wire_holds(sigmap, *link, range, is_full_port)) {
                if (link->grouping == 2) {
                    refuse_link(*link, ADDEND_WIRE_TOO_NARROW);
                    refused.insert(link);
                    continue;
                }
                decline_grouping(*link, ADDEND_WIRE_TOO_NARROW);
            }
            range_of[link->consumer] = p_range(sigmap, link->consumer, link, range);
            full_port_of[link->consumer] = p_range_is_full_port(link->consumer, link, is_full_port);
        }
        remove_links(links, refused);
    }

    // Rule 2: a loop of links has no head, and could not be placed. Each loop
    // loses one link whose source has a P register, or any link if none has;
    // of several, the one into the cell first in name order. The cell it
    // entered is then a head, so rule 1's width walk runs again from the new
    // heads.
    void break_loops(SigMap &sigmap, std::vector<CascadeLink> &links)
    {
        pool<RTLIL::Cell *> heads_before = heads_of(links);
        pool<const CascadeLink *> cut;
        for (const CascadeLink *dropped : links_that_break_loops(links)) {
            cut.insert(dropped);
            refuse_link(*dropped, CASCADE_LOOP);
        }
        remove_links(links, cut);

        pool<RTLIL::Cell *> new_heads;
        for (auto head : heads_of(links))
            if (!heads_before.count(head)) {
                new_heads.insert(head);
                if (verbose)
                    log("  cascade: %s.%s is a head now: its loop lost a link\n", log_id(head->module), log_id(head));
            }
        if (!new_heads.empty())
            drop_narrow_links(sigmap, links, &new_heads);
    }

    // Walk back from each link along the links into its source. A walk that
    // comes back to the link's consumer has found a loop. Returns the link to
    // drop from each loop, once per loop, in the order the loops are found.
    // Plain and PCIN>>17 links alike: a consumer has one link into it.
    template <typename Link> static std::vector<const Link *> links_that_break_loops(const std::vector<Link> &links)
    {
        dict<RTLIL::Cell *, const Link *> link_into;
        for (const Link &link : links)
            link_into[link.consumer] = &link;
        pool<const Link *> on_a_cut_loop;
        std::vector<const Link *> cut;
        for (const Link &start : links) {
            if (on_a_cut_loop.count(&start))
                continue;
            std::vector<const Link *> walked = {&start};
            RTLIL::Cell *cell = start.source;
            // Bounded, so a walk that enters a loop it did not start on ends.
            for (size_t steps = 0; steps < links.size(); steps++) {
                if (cell == start.consumer) {
                    for (const Link *link : walked)
                        on_a_cut_loop.insert(link);
                    cut.push_back(loop_link_to_drop(walked));
                    break;
                }
                auto in = link_into.find(cell);
                if (in == link_into.end())
                    break;
                walked.push_back(in->second);
                cell = in->second->source;
            }
        }
        return cut;
    }

    // The loop link to drop: one whose source has a P register, the one into
    // the cell first in name order. No CREG link is left by now (rule 1, or
    // the PCIN>>17 finder), so a loop's register is a PREG. A loop with no
    // register at all, a combinational loop in the RTL, drops the link into the
    // cell first in name order.
    template <typename Link> static const Link *loop_link_to_drop(const std::vector<const Link *> &loop)
    {
        const Link *chosen = nullptr;
        for (const Link *link : loop) {
            if (!link->source->getParam(ID(PREG)).as_bool())
                continue;
            if (chosen == nullptr || name_sorts_first(link->consumer, chosen->consumer))
                chosen = link;
        }
        if (chosen == nullptr)
            for (const Link *link : loop)
                if (chosen == nullptr || name_sorts_first(link->consumer, chosen->consumer))
                    chosen = link;
        return chosen;
    }

    // Rule 3: a source with several consumers keeps the link to the one whose
    // chain below is longest; of equal ones, the consumer first in name order.
    // Lengths are counted on the links rules 1 and 2 left, before any is made.
    void one_consumer_per_source(std::vector<CascadeLink> &links)
    {
        dict<RTLIL::Cell *, std::vector<const CascadeLink *>> links_out_of;
        for (const CascadeLink &link : links)
            links_out_of[link.source].push_back(&link);
        dict<RTLIL::Cell *, int> length_of;
        pool<const CascadeLink *> dropped;
        for (auto &it : links_out_of) {
            if (GetSize(it.second) < 2)
                continue;
            const CascadeLink *kept = it.second[0];
            for (const CascadeLink *link : it.second) {
                int length = chain_length_from(link->consumer, links_out_of, length_of);
                int kept_length = chain_length_from(kept->consumer, links_out_of, length_of);
                if (length > kept_length || (length == kept_length && name_sorts_first(link->consumer, kept->consumer)))
                    kept = link;
            }
            for (const CascadeLink *link : it.second)
                if (link != kept) {
                    dropped.insert(link);
                    refuse_link(*link, CASCADE_SHORTER);
                }
        }
        remove_links(links, dropped);
    }

    // Rule 4: a chain holds at most chain_max cells. The link that would make it
    // longer stays on C, and the count starts again below it.
    void limit_chain_length(std::vector<CascadeLink> &links)
    {
        pool<const CascadeLink *> cut;
        dict<RTLIL::Cell *, int> cells_up_to;
        for (const CascadeLink *link : links_from_heads(links, nullptr)) {
            int cells = cells_up_to.count(link->source) ? cells_up_to.at(link->source) : 1;
            if (cells >= chain_max) {
                cut.insert(link);
                refuse_link(*link, CASCADE_TOO_LONG);
                cells_up_to[link->consumer] = 1;
            } else
                cells_up_to[link->consumer] = cells + 1;
        }
        remove_links(links, cut);
    }

    // The cells on the longest chain that starts at `cell`. Rule 2 has cut
    // every loop, so the walk ends.
    static int chain_length_from(RTLIL::Cell *cell, const dict<RTLIL::Cell *, std::vector<const CascadeLink *>> &links_out_of,
                                 dict<RTLIL::Cell *, int> &length_of)
    {
        auto known = length_of.find(cell);
        if (known != length_of.end())
            return known->second;
        int longest = 0;
        auto out = links_out_of.find(cell);
        if (out != links_out_of.end())
            for (const CascadeLink *link : out->second)
                longest = std::max(longest, chain_length_from(link->consumer, links_out_of, length_of));
        return length_of[cell] = longest + 1;
    }

    // The cells on the chain that starts at each head.
    static dict<RTLIL::Cell *, int> chain_cells_by_head(const std::vector<CascadeLink> &links)
    {
        dict<RTLIL::Cell *, std::vector<const CascadeLink *>> links_out_of;
        for (const CascadeLink &link : links)
            links_out_of[link.source].push_back(&link);
        dict<RTLIL::Cell *, int> length_of, cells_of_head;
        for (auto head : heads_of(links))
            cells_of_head[head] = chain_length_from(head, links_out_of, length_of);
        return cells_of_head;
    }

    // The cells in the longest chain the links form; 0 when there is none.
    static int longest_chain_in(const std::vector<CascadeLink> &links)
    {
        int longest = 0;
        for (auto &it : chain_cells_by_head(links))
            longest = std::max(longest, it.second);
        return longest;
    }

    // Name order is text order, never IdString order, which is the order the
    // names were first made in the run.
    static bool name_sorts_first(RTLIL::Cell *a, RTLIL::Cell *b) { return RTLIL::sort_by_name_str<RTLIL::Cell>()(a, b); }

    // The accumulators have a formula too: the full port.
    bool has_p_range_formula(RTLIL::Cell *cell)
    {
        const std::string &mode = mode_name_of.at(cell);
        return P_RANGE_ROWS.count(mode) || ACCUMULATOR_MODES.count(mode);
    }

    // True when only the 50-bit port bounds what the cell's P can reach.
    bool p_range_is_full_port(RTLIL::Cell *cell, const CascadeLink *incoming, bool source_is_full_port)
    {
        if (!P_RANGE_ROWS.count(mode_name_of.at(cell))) // an accumulator, or a mode with no formula
            return true;
        return incoming != nullptr && source_is_full_port;
    }

    // The largest magnitude the cell's P can reach; 0 when only the port bounds
    // it. `incoming` is the link on its C, or nullptr for a head, and
    // `source_range` is that link's source's range.
    uint64_t p_range(SigMap &sigmap, RTLIL::Cell *cell, const CascadeLink *incoming, uint64_t source_range)
    {
        auto row = P_RANGE_ROWS.find(mode_name_of.at(cell));
        if (row == P_RANGE_ROWS.end())
            return 0;
        uint64_t range = cell_product_bound(sigmap, cell, row->second.operands);
        if (incoming != nullptr) {
            range += source_range;
            if (incoming->addend_bits > 0)
                range += uint64_t(1) << (incoming->addend_bits - 1);
        } else if (row->second.adds_c)
            range += uint64_t(1) << (signed_width(sigmap(cell->getPort(ID(C)))) - 1);
        return range;
    }

    // Move one link from the consumer's C to the dedicated wire. P is left
    // alone: it keeps driving whatever else reads it.
    void make_link(RTLIL::Module *module, SigMap &sigmap, const CascadeLink &link)
    {
        RTLIL::Wire *wire = module->addWire(NEW_ID, DSPV4_P_WIDTH);
        link.source->setPort(ID(PCOUT), wire);
        pcout_in_use.insert(link.source);
        link.consumer->setPort(ID(PCIN), wire);
        if (link.grouping == 0) {
            link.consumer->unsetPort(ID(C));
            change_mode(link.consumer, CASCADE_WORD.at(link.consumer_mode));
            return;
        }
        // The finder tries the groupings on this mode only.
        log_assert(link.consumer_mode == ADDEND_CONSUMER_MODE);
        make_addend_link(module, sigmap, link);
    }

    // Give an emitted cell a new mode, and move it in the tally that the
    // `modes inferred` line prints.
    void change_mode(RTLIL::Cell *cell, const std::string &new_name)
    {
        std::string &name = mode_name_of.at(cell);
        dspv4_apply_mode(cell, dspv4_mode(new_name.c_str()));
        if (--mode_count[name] == 0)
            mode_count.erase(name);
        mode_count[new_name]++;
        name = new_name;
    }

    // Which adders an offer takes and what result it makes. Nothing here
    // writes a reason, so emit() and the pattern's hook can both call it.
    struct EarlyOffer {
        bool feedback_on_add = false;
        bool feedback_on_acc = false;
        bool feedback = false;
        RTLIL::Cell *acc_cell = nullptr;
        RTLIL::Cell *out_cell = nullptr;
        SigSpec dsp_result;
    };

    // Which result and M registers the offer takes. A result register it
    // leaves out is listed in refused_registers, not written; the caller
    // writes the list with write_refused_registers().
    struct LateOffer {
        RTLIL::Cell *ff_cell = nullptr;
        RTLIL::Cell *ff2_cell = nullptr;
        RTLIL::Cell *mff_cell = nullptr;
        int read_width = 0;
        std::vector<Dspv4Report> refused_registers;
    };

    EarlyOffer resolve_offer_early(const ql_dspv4_pm::state_ql_dspv4_t &st) const
    {
        EarlyOffer offer;

        // A matched flop is an accumulator only when its output comes back
        // round as an adder's other operand. Otherwise it is an ordinary
        // pipeline register on the result, which the DSP's P register can hold
        // just as well -- same register, different mode.
        //
        // With two adders the feedback can close on either one: Yosys keeps the
        // RTL's bracketing, so `(a*b + p) + c` puts p on `add` and
        // `p + (a*b + c)` puts it on `acc`. Both are A*B + P + C; the C
        // selection in emit() reads which adder is free from these two flags.
        offer.feedback_on_add = st.ff != nullptr && st.add != nullptr && st.ff->getPort(ID::Q) == st.add->getPort(st.add_ba);
        offer.feedback_on_acc = st.ff != nullptr && st.acc != nullptr && st.ff->getPort(ID::Q) == st.acc->getPort(st.acc_ba);
        offer.feedback = offer.feedback_on_add || offer.feedback_on_acc;

        // The `acc` slot is the C adder of the three-input MULT_ACC_C shape,
        // and that shape exists only when the chain ends in an accumulator
        // flop. Without the flop, a second chained adder is an ordinary
        // addition of its own: the DSP has one C port and no third input, so
        // there is nowhere to put it.
        //
        // Gating it here rather than in the pattern is deliberate -- pmgen
        // matches `acc` before `ff`, so the pattern cannot ask whether a flop
        // followed. Leaving it ungated made a plain two-deep adder chain fail
        // three ways at once: C was taken from the second adder (the wrong
        // operand), the second addition was never expressed because classify()
        // only reads `acc` under `ff`, and autoremove() deleted that adder
        // anyway -- leaving its result net with no driver at all.
        offer.acc_cell = offer.feedback ? st.acc : nullptr;
        if (offer.acc_cell != nullptr) {
            IdString acc_ab = st.acc_ba == ID::A ? ID::B : ID::A;
            bool sum_signed = st.add->getParam(ID::A_SIGNED).as_bool();
            if (!dspv4_extends_cleanly(sigmapper(offer.acc_cell->getPort(acc_ab)), sigmapper(st.add->getPort(ID::Y)), sum_signed))
                offer.acc_cell = nullptr;
        }

        // Which cell's output this DSP actually produces.
        offer.out_cell = offer.acc_cell != nullptr ? offer.acc_cell : st.add != nullptr ? st.add : st.mul;
        offer.dsp_result = offer.out_cell->getPort(ID::Y);
        return offer;
    }

    LateOffer resolve_offer_late(const ql_dspv4_pm::state_ql_dspv4_t &st, const EarlyOffer &early) const
    {
        LateOffer offer;

        bool result_signed = dspv4_result_signed(early.out_cell);

        // Absorb the flop only if what it registers is that result.
        if (st.ff != nullptr) {
            const char *refused = dspv4_result_register_refusal(sigmapper, st.ff, early.dsp_result, result_signed);
            if (refused != nullptr)
                offer.refused_registers.push_back({st.ff, refused});
            else
                offer.ff_cell = st.ff;
        }

        // Second output register stage: `mul -> reg -> reg` with no adder. The
        // DSP has two register positions between the multiplier and P, so both
        // stages come inside -- the first in M, the second in P. Phase 3 lists
        // "output-register absorption beyond the single PREG stage" under Not
        // attempted; this is that case for the depth the hardware has.
        //
        // Only without an adder: with one, both stages sit downstream of the ALU
        // and M is upstream of it, so only P is reachable.
        if (st.add == nullptr && early.acc_cell == nullptr && offer.ff_cell != nullptr && st.ff2 != nullptr) {
            if (dspv4_second_register_extends(sigmapper, offer.ff_cell, st.ff2, result_signed))
                offer.ff2_cell = st.ff2;
            else
                offer.refused_registers.push_back({st.ff2, "the bits above the first register are not an extension of it"});
        }

        // The M register -- a flop between the multiply and the adder, held in
        // QL_DSP4_M_DFFR_50 rather than left in fabric.
        //
        // Ignored when no adder matched: then the product register IS the result
        // register and belongs in P, which ff_cell above already covers. Taking
        // it here as well would double-absorb, because pmgen can hand the same
        // cell to both `mff` and `ff` -- both index on the product.
        offer.mff_cell = (st.add != nullptr) ? st.mff : nullptr;

        // Reassign for the two-stage output shape: the flop `ff` matched becomes
        // the M register and the second one becomes P. Everything downstream
        // keys off ff_cell for P -- the PREG parameter, CEP, ACCRSTN, the result
        // net, autoremove -- so swapping here means the rest of emit() needs no
        // special case at all.
        if (offer.ff2_cell != nullptr) {
            offer.mff_cell = offer.ff_cell;
            offer.ff_cell = offer.ff2_cell;
        }

        offer.read_width = GetSize(offer.ff_cell != nullptr ? offer.ff_cell->getPort(ID::Q) : early.dsp_result);
        return offer;
    }

    // Note the result registers an offer leaves out. Unlike refuse_register(),
    // these overwrite an earlier reason for the same register. They are
    // tallied after the matcher has finished, and only for the ones still
    // standing -- see the sweep in execute().
    void write_refused_registers(const LateOffer &offer)
    {
        for (auto &report : offer.refused_registers)
            refused_output_reg[report.cell] = report.reason;
    }

    // Absorbing `acc` makes the first adder's sum internal to the DSP, so it
    // must have exactly one reader -- `acc` itself. The pattern carries no
    // fanout guard on that net, because when `acc` is NOT absorbed the sum is
    // the DSP's P output and any number of readers can have it. This is the
    // one shape where it matters, so the check lives here.
    // Refuse the match rather than just dropping acc_cell: classify() reads
    // st.acc directly, so a null acc_cell with st.acc still set would emit a
    // MULT_ACC_C control word for a cell that does not implement the second
    // addition. pmgen then offers the same shape without `acc`, which is a
    // plain MULT_ACC with the C adder left in fabric.
    bool refuse_first_sum_readers(const ql_dspv4_pm::state_ql_dspv4_t &st, const EarlyOffer &early)
    {
        if (early.acc_cell == nullptr || st.add_nusers <= 2)
            return false;
        log_debug(DSPV4_PATTERN_MARKER "  %s: not fused as MULT_ACC_C -- the first adder's sum has "
                                       "%d readers, and absorbing the second adder would strip it\n",
                  log_id(st.mul), st.add_nusers - 1);
        refuse(early.acc_cell, "adder: the first sum has other readers, so this adder cannot join the cell");
        return true;
    }

    // The DSP produces 50 bits of P and nothing above it. A wider result
    // has to be refused, not truncated. dspv4_wide_out used to take the low
    // DSPV4_P_WIDTH bits and leave the rest of the design's net with no
    // driver, which write_verilog renders as x and `check` does not flag.
    // A 64-bit accumulator came out as
    //   assign p = { 14'hxxxx, <acc>[49:0] };
    // and reported one inferred cell and no problems. It now asserts instead.
    //
    // wreduce narrows most over-declared results before this pass, so what
    // reaches here is a genuine one -- an accumulator's width cannot be
    // reduced below what it accumulates, and bit 50 of a 50-bit C plus a
    // product is a real carry.
    //
    // Refusing costs the fused shape, not the multiply: the matcher then
    // offers the same product without the adder, so it still lands in a DSP
    // and only the wide addition stays soft. Same trade as the C-operand
    // guard in emit().
    bool refuse_wide_result(const ql_dspv4_pm::state_ql_dspv4_t &st, const EarlyOffer &early)
    {
        int width = GetSize(early.dsp_result);
        if (width <= DSPV4_P_WIDTH)
            return false;
        log_debug(DSPV4_PATTERN_MARKER "  %s: not fused -- %d-bit result exceeds the %d-bit P "
                                       "port\n",
                  log_id(st.mul), width, DSPV4_P_WIDTH);
        refuse(early.out_cell,
               stringf("%s: its %d-bit result exceeds the %d-bit P port", early.out_cell == st.mul ? "multiply" : "adder", width, DSPV4_P_WIDTH));
        return true;
    }

    // The DSP has no truncation between its multiplier and its ALU. When the
    // RTL keeps fewer product bits than the operands make and then reads the
    // result above that cut, the hardware fills those bits from the full
    // product where the RTL had padding. A result no wider than the kept
    // product is still exact: the low bits of a sum depend only on the low
    // bits of its operands.
    bool refuse_product_cut(const ql_dspv4_pm::state_ql_dspv4_t &st, const LateOffer &late)
    {
        int full_product = st.mul->getParam(ID::A_WIDTH).as_int() + st.mul->getParam(ID::B_WIDTH).as_int();
        int kept = GetSize(st.mul->getPort(ID::Y));
        int read = late.read_width;
        if (kept >= full_product || read <= kept)
            return false;
        log_debug(DSPV4_PATTERN_MARKER "  %s: not fused -- the RTL keeps %d of %d product bits "
                                       "but reads the %d-bit result above that cut\n",
                  log_id(st.mul), kept, full_product, read);
        if (st.add != nullptr)
            refuse(st.add, stringf("adder: the RTL cuts the product to %d bits and reads above the cut", kept));
        else
            refuse_register(late.ff_cell, stringf("the RTL cuts the product to %d bits and it reads above the cut", kept));
        return true;
    }

    // The same cut one adder later. With `acc` absorbed the first sum is
    // internal to the DSP and added at full width; an RTL that kept it
    // narrower wrapped there, then sign-extended. A sum no wider than its
    // operands plus one bit cannot have wrapped, so only a genuine cut is
    // refused.
    bool refuse_first_sum_cut(const ql_dspv4_pm::state_ql_dspv4_t &st, const EarlyOffer &early, const LateOffer &late)
    {
        if (early.acc_cell == nullptr)
            return false;
        int full_sum = std::max(st.add->getParam(ID::A_WIDTH).as_int(), st.add->getParam(ID::B_WIDTH).as_int()) + 1;
        int kept_sum = GetSize(st.add->getPort(ID::Y));
        int read = late.read_width;
        if (kept_sum >= full_sum || read <= kept_sum)
            return false;
        log_debug(DSPV4_PATTERN_MARKER "  %s: not fused -- the RTL keeps %d of %d first-sum "
                                       "bits but reads the %d-bit result above that cut\n",
                  log_id(st.mul), kept_sum, full_sum, read);
        refuse(early.acc_cell, stringf("adder: the RTL cuts the first sum to %d bits and reads above the cut", kept_sum));
        return true;
    }

    // Why the M register cannot go in the M bank, or null when it can.
    const char *m_register_refusal(const LateOffer &late)
    {
        if (dspv4_flop_attrs_block(late.mff_cell))
            return "it carries keep or a non-zero init";
        return nullptr;
    }

    // Not for the two-stage shape: the pattern's dspv4_two_stage_one_clock
    // filter checks its two clocks.
    bool m_and_result_clocks_differ(const LateOffer &late)
    {
        return late.ff2_cell == nullptr && late.ff_cell != nullptr &&
               sigmapper(late.mff_cell->getPort(ID(CLK))) != sigmapper(late.ff_cell->getPort(ID(CLK)));
    }

    // If the M register cannot go in, the whole offer is refused, not just the
    // register: the adder reads it. A DSP that kept the adder and left the flop
    // out would add the unregistered product and strand the flop's net. pmgen
    // then offers the smaller shape.
    bool refuse_m_register(const ql_dspv4_pm::state_ql_dspv4_t &st, const LateOffer &late)
    {
        if (late.mff_cell == nullptr)
            return false;
        const char *why = m_register_refusal(late);
        if (why == nullptr)
            return false;
        log_debug(DSPV4_PATTERN_MARKER "  %s: not fused -- M register cannot be absorbed "
                                       "(%s), and the adder reads it\n",
                  log_id(st.mul), why);
        refuse(st.add, std::string("adder: it reads an M register that cannot go in: ") + why);
        refuse_register(late.mff_cell, why);
        // A clock clash is between M and the result register; the next offer
        // can keep M and leave the result register out.
        if (m_and_result_clocks_differ(late))
            refuse_register(late.ff_cell, "its clock differs from the M register's");
        return true;
    }

    // The checks the pattern makes on the whole offer, just before it accepts
    // it. They run in emit()'s order, so a refused offer gets the reasons
    // emit() would give it. True when the offer is refused.
    bool offer_refused(const ql_dspv4_pm::state_ql_dspv4_t &st)
    {
        const EarlyOffer early = resolve_offer_early(st);
        if (refuse_first_sum_readers(st, early) || refuse_wide_result(st, early))
            return true;
        // The only place the left-out result registers are written. After the
        // two checks above, so an offer they refuse names none. Before the
        // checks below, so an offer they refuse still names them.
        const LateOffer late = resolve_offer_late(st, early);
        write_refused_registers(late);
        return refuse_product_cut(st, late) || refuse_first_sum_cut(st, early, late) || refuse_m_register(st, late);
    }

    bool emit(ql_dspv4_pm &pm, RTLIL::Module *module)
    {
        auto &st = pm.st_ql_dspv4;
        std::string why;
        // This offer starts with no summary lines of its own; see left_in_fabric.
        left_in_fabric.clear();
        walk_counts.clear();
        walk_end_none = walk_end_exhausted = 0;

        // A flop another DSP already took never reaches here: the pattern's
        // dspv4_flop_unclaimed filters refuse it on every match that holds one.
        const EarlyOffer early = resolve_offer_early(st);
        const bool feedback_on_add = early.feedback_on_add;
        const bool feedback = early.feedback;
        RTLIL::Cell *const acc_cell = early.acc_cell;
        const SigSpec &dsp_result = early.dsp_result;

        const char *mode_name = classify(pm, feedback, why);

        // The pattern's offer check has written the result registers this
        // offer leaves out.
        const LateOffer late = resolve_offer_late(st, early);
        RTLIL::Cell *const ff_cell = late.ff_cell;
        RTLIL::Cell *const ff2_cell = late.ff2_cell;
        RTLIL::Cell *const mff_cell = late.mff_cell;

        // The pattern's two-stage filters refuse these before emit() runs. If
        // one gets here, their gate (dspv4_two_stage) no longer matches
        // resolve_offer_late(), and emit() would fold registers it must refuse.
        if (ff2_cell != nullptr) {
            log_assert(sigmapper(mff_cell->getPort(ID::CLK)) == sigmapper(ff_cell->getPort(ID::CLK)));
            log_assert(!dspv4_sig_kept(mff_cell->getPort(ID::Q)));
            log_assert(!dspv4_flop_attrs_block(ff_cell));
        }

        // Diagnostic for the case the guards cannot see: pmgen never
        // offered an M register at all. Without this the pass is silent about a
        // product register it did not take, which is indistinguishable from
        // there not being one.
        if (ys_debug() && st.mff == nullptr) {
            SigSpec muly = sigmapper(st.mul->getPort(ID::Y));
            for (auto c : module->cells()) {
                if (!c->hasPort(ID::D) || !c->hasPort(ID::Q))
                    continue;
                SigSpec d = sigmapper(c->getPort(ID::D));
                bool touches = false;
                for (auto bit : d)
                    for (auto ybit : muly)
                        if (bit == ybit)
                            touches = true;
                if (!touches)
                    continue;
                log_debug("  %s: product register %s (%s) not offered as an M "
                          "stage -- D is %d bits of a %d-bit product, "
                          "CLK_POLARITY=%d, product has %d user(s)\n",
                          log_id(st.mul), log_id(c), log_id(c->type), GetSize(d), GetSize(muly),
                          c->hasParam(ID(CLK_POLARITY)) ? c->getParam(ID(CLK_POLARITY)).as_bool() : -1, st.mul_nusers);
            }
        }
        // If the M register cannot go in, the whole fusion has to be refused --
        // NOT just the register. `add` was indexed on this flop's Q, so the
        // adder about to be absorbed reads it. Keeping the adder while leaving
        // the flop behind would emit a DSP that adds the *unregistered* product
        // and delete the flop's only reader with it: a lost pipeline stage and a
        // stranded net. Returning false lets pmgen offer the smaller shape
        // instead, which is a bare MULT with the product register in P.
        if (mff_cell != nullptr) {
            const char *why = nullptr;

            // The bank is DFFR: synchronous, active-low, resetting to zero.
            if (mff_cell->hasPort(ID(SRST)) && !mff_cell->getParam(ID(SRST_VALUE)).is_fully_zero())
                why = "it resets to a non-zero value, and the bank resets to zero";

            // M and P are separate banks but share one CLK pin. Their resets
            // need not agree (M takes RSTN, P takes ACCRSTN); their clocks must.
            // The two-stage shape never gets here with two clocks: the pattern's
            // dspv4_two_stage_one_clock filter refuses it.
            else if (ff2_cell == nullptr && ff_cell != nullptr && sigmapper(mff_cell->getPort(ID(CLK))) != sigmapper(ff_cell->getPort(ID(CLK))))
                why = "its clock differs from the output register's";

            // D may be WIDER than the product. wreduce narrows the multiply when
            // the upper product bits reach nothing downstream but leaves the
            // register at its declared width, so D arrives as the product with
            // sign padding on top -- see the diagram in ql-dspv4.pmg. The
            // pattern already checked that the product occupies D's low bits;
            // what is left is to confirm the bits above it really are that
            // padding, and not a concatenation with unrelated data.
            //
            // Absorbing the wider register is sound: the M bank and the ALU are
            // 50 bits and sign-extend, which is the same padding.
            else {
                SigSpec d = sigmapper(mff_cell->getPort(ID::D));
                SigSpec y = sigmapper(st.mul->getPort(ID::Y));
                bool sgn = st.mul->getParam(ID::A_SIGNED).as_bool() && st.mul->getParam(ID::B_SIGNED).as_bool();
                SigBit pad = sgn ? y[GetSize(y) - 1] : SigBit(State::S0);
                for (int i = GetSize(y); i < GetSize(d); i++)
                    if (d[i] != pad) {
                        why = sgn ? "the bits above the product are not a sign "
                                    "extension of it"
                                  : "the bits above the product are not zero";
                        break;
                    }
            }

            if (why != nullptr) {
                log_debug("  %s: not fused -- M register cannot be absorbed "
                          "(%s), and the adder reads it\n",
                          log_id(st.mul), why);
                refuse(st.add, std::string("adder: it reads an M register that cannot go in: ") + why);
                refuse_register(mff_cell, why);
                // A clock clash is between M and the result register; the next
                // offer can keep M and leave the result register out.
                if (ff2_cell == nullptr && ff_cell != nullptr && sigmapper(mff_cell->getPort(ID(CLK))) != sigmapper(ff_cell->getPort(ID(CLK))))
                    refuse_register(ff_cell, "its clock differs from the M register's");
                return false;
            }
        }

        // The adder's product-side operand may be WIDER than the product, with
        // sign padding above it -- see the note on the `add` index in the .pmg.
        // The pattern checked that the product occupies the low bits; confirm the
        // rest really is a sign extension of it and not a concatenation with
        // something else. Sound for the same reason as the M register: the ALU is
        // 64 bits and sign-extends, so the padding is what it would add itself.
        if (st.add != nullptr) {
            SigSpec op = sigmapper(st.add->getPort(st.add_mul_port));
            SigSpec src = sigmapper(st.mff != nullptr && mff_cell != nullptr ? mff_cell->getPort(ID::Q) : st.mul->getPort(ID::Y));
            bool sgn = st.mul->getParam(ID::A_SIGNED).as_bool() && st.mul->getParam(ID::B_SIGNED).as_bool();
            SigBit pad = sgn ? src[GetSize(src) - 1] : SigBit(State::S0);
            for (int i = GetSize(src); i < GetSize(op); i++)
                if (op[i] != pad) {
                    log_debug("  %s: not fused -- the adder reads the product "
                              "with padding that is not a sign extension of it\n",
                              log_id(st.mul));
                    refuse(st.add, "adder: it reads the product padded with something other than its sign");
                    return false;
                }
        }

        // feedback is derived from st.ff, so a rejected flop must not leave a
        // mode that reads P back without the P register (CR-5). Unreachable as
        // the matches stand; refusing beats emitting a combinational loop.
        if (feedback && ff_cell == nullptr) {
            log_debug("  %s: not fused -- accumulator flop does not register "
                      "the DSP result\n",
                      log_id(st.mul));
            refuse_register(st.ff, "it does not register the DSP result");
            return false;
        }

        if (mode_name == nullptr) {
            log_debug("  %s: not fused -- %s\n", log_id(st.mul), why.c_str());
            refuse(st.add, "adder: " + why);
            refuse(st.acc, "adder: " + why);
            return false;
        }

        // What the RTL asked to keep. Each fusion step deletes the net between
        // the two cells it joins, so the check is per step: `add` consumes the
        // product, `acc` consumes `add`'s sum, and an absorbed flop consumes
        // whichever of them produced the result. Refusing here degrades the
        // shape by one step instead of pushing the multiply to fabric.
        if (st.add != nullptr && dspv4_sig_kept(st.mul->getPort(ID::Y))) {
            log_debug("  %s: not fused -- the product is marked keep\n", log_id(st.mul));
            refuse(st.add, "adder: the product it reads is marked keep");
            return false;
        }
        if (acc_cell != nullptr && dspv4_sig_kept(st.add->getPort(ID::Y))) {
            log_debug("  %s: not fused -- the first sum is marked keep\n", log_id(st.mul));
            refuse(acc_cell, "adder: the first sum it reads is marked keep");
            return false;
        }
        if (ff_cell != nullptr && dspv4_sig_kept(dsp_result)) {
            log_debug("  %s: not fused -- the registered value is marked keep\n", log_id(st.mul));
            refuse_register(ff_cell, "the value it registers is marked keep");
            return false;
        }
        for (auto c : {st.add, acc_cell})
            if (c != nullptr && c->get_bool_attribute(ID::keep)) {
                log_debug("  %s: not fused -- %s is marked keep\n", log_id(st.mul), log_id(c));
                refuse(c, "adder: it is marked keep");
                return false;
            }
        // The two-stage shape's second register never gets here with these: the
        // pattern's dspv4_second_register_plain filter refuses it.
        if (ff2_cell == nullptr && ff_cell != nullptr && dspv4_flop_attrs_block(ff_cell)) {
            log_debug("  %s: not fused -- the output flop carries keep or a "
                      "non-zero init, which the DSP's P register cannot "
                      "express\n",
                      log_id(st.mul));
            refuse_register(ff_cell, "it carries keep or a non-zero init");
            return false;
        }

        // Operand assignment and capacity.
        //
        // The multiplier is signed (Baugh-Wooley), so an UNSIGNED operand needs
        // a spare bit to stay positive: an 18-bit unsigned value with bit 17
        // set lands on the 18-bit B port and is read as negative. That is not a
        // corner case -- it is half of all random values, and it produces a
        // plausible wrong product rather than any kind of error.
        //
        // Hence capacity is the port width for a signed operand and one less
        // for an unsigned one. Try both assignments and take one that fits;
        // when both do, the wider operand goes to the 32-bit port.
        SigSpec ma = st.mul->getPort(ID::A), mb = st.mul->getPort(ID::B);
        bool a_signed = st.mul->getParam(ID::A_SIGNED).as_bool();
        bool b_signed = st.mul->getParam(ID::B_SIGNED).as_bool();

        auto fits = [](int w, bool sgn, int port) { return w <= (sgn ? port : port - 1); };

        // Decided before the operand-capacity test below, so rewriting
        // ma/mb leaves every later stage unchanged.
        RTLIL::Cell *padd_cell = nullptr;
        RTLIL::Cell *ad_flop_cell = nullptr;
        SigSpec md;
        bool d_signed = false;

        // The DSP has one pre-adder. When both multiply operands are sums,
        // one of them stays in fabric -- so absorb the wider, whose carry
        // chain costs more, and fall back to the narrower if it does not fit.
        std::vector<std::pair<RTLIL::Cell *, bool>> preadd_candidates;
        if (st.preadder_on_a != nullptr && st.preadder_on_a == st.preadder_on_b) {
            // One adder feeding both multiplier ports is the squaring shape,
            // which needs AMULTSEL and BMULTSEL together. Absorbing it would
            // rewrite one port and leave the other reading a deleted cell.
            //
            // The nusers filter does not catch this: two ports of one cell
            // reading the same wire count as one reader, so nusers is 2 and
            // the filter passes.
            refuse(st.preadder_on_a, "pre-adder: it feeds both multiply operands (squaring)");
        } else {
            if (st.preadder_on_a != nullptr)
                preadd_candidates.emplace_back(st.preadder_on_a, true);
            if (st.preadder_on_b != nullptr)
                preadd_candidates.emplace_back(st.preadder_on_b, false);
        }
        std::stable_sort(preadd_candidates.begin(), preadd_candidates.end(),
                         [](const std::pair<RTLIL::Cell *, bool> &l, const std::pair<RTLIL::Cell *, bool> &r) {
                             return preadder_operand_width(l.first) > preadder_operand_width(r.first);
                         });

        // Why a two-deep chain stayed on the one-stage D side, when it did.
        const char *chain_kept_on_d = nullptr;
        for (auto &candidate : preadd_candidates) {
            RTLIL::Cell *preadd = candidate.first;
            bool sum_on_a = candidate.second;

            SigSpec first_addend = preadd->getPort(ID::A), second_addend = preadd->getPort(ID::B);
            bool first_addend_signed = preadd->getParam(ID::A_SIGNED).as_bool();
            bool second_addend_signed = preadd->getParam(ID::B_SIGNED).as_bool();
            SigSpec other = sum_on_a ? mb : ma;
            bool other_signed = sum_on_a ? b_signed : a_signed;
            bool preadd_is_sub = preadd->type == ID($sub);
            RTLIL::Cell *ad_flop = sum_on_a ? st.ad_flop_on_a : st.ad_flop_on_b;

            // The pass absorbs the adder and lets the DSP recompute the sum, so
            // the DSP's result has to mean the same thing the RTL's did. Three
            // ways it does not.
            //
            // With an AD register in the way the value to check is the flop's
            // D, not the multiply port: the port is the flop's Q, whose upper
            // bits come from the flop rather than from the adder.
            SigSpec sum_port = ad_flop != nullptr ? ad_flop->getPort(ID::D) : (sum_on_a ? ma : mb);
            bool sum_port_signed = sum_on_a ? a_signed : b_signed;
            SigSpec adder_result = preadd->getPort(ID::Y);
            const char *unsafe = nullptr;

            // The adder's own result is narrower than the sum it computes, so
            // the RTL wraps where the DSP's wider pre-adder would not.
            if (GetSize(adder_result) < preadder_result_width(preadd))
                unsafe = "it truncates its own sum, which the DSP would not";

            // The multiply reads the sum with a signedness the adder did not
            // produce, so the same bits mean different numbers.
            else if (first_addend_signed != sum_port_signed || second_addend_signed != sum_port_signed)
                unsafe = "its operand signedness differs from the multiply port";

            // With an AD flop the check above reads the flop's D, which no
            // longer says how much of the sum the multiply takes. Compare
            // against the bits the sum actually needs, not the width it was
            // declared at: a 32-bit flop holding the sum of two 16-bit numbers
            // still only carries 17 bits of value, and a port that reads all
            // 17 loses nothing.
            else if (ad_flop != nullptr && GetSize(sum_on_a ? ma : mb) < preadder_result_width(preadd))
                unsafe = "the multiply reads fewer bits of its registered sum than it produces";

            // An unsigned subtract wraps at its own width where the DSP's
            // pre-adder goes negative: for 17-bit `d - a` with d < a the RTL
            // holds 131071 and the DSP holds -1. Addition never needed this
            // question, because an unsigned sum is always positive.
            //
            // The two agree only while the product stays inside the width the
            // RTL wraps at: the values are congruent modulo 2^width and
            // multiplication preserves that, so a product kept no wider than
            // that wraps to the same bits. One bit past it and the sign shows
            // through. The RTL wraps at the narrower of the subtract and what
            // the multiply reads of it: `ad[11:0] * b` over a 16-bit `ad`
            // wraps at 12, so a 14-bit product is already past it.
            else if (preadd_is_sub && !sum_port_signed &&
                     GetSize(st.mul->getPort(ID::Y)) > std::min(GetSize(adder_result), GetSize(sum_on_a ? ma : mb)))
                unsafe = "an unsigned subtract wraps where the DSP signs";

            // Bits above the sum must be its sign extension. A constant pad
            // makes the RTL value non-negative while the DSP keeps the sign.
            else {
                for (int i = GetSize(adder_result); i < GetSize(sum_port); i++)
                    if (sum_port[i] != (sum_port_signed ? adder_result[GetSize(adder_result) - 1] : State::S0)) {
                        unsafe = "the multiply operand pads its sum instead of extending its sign";
                        break;
                    }
            }

            if (unsafe != nullptr) {
                refuse(preadd, std::string("pre-adder: ") + unsafe);
                log_debug("  %s: pre-adder not fused -- %s\n", log_id(st.mul), unsafe);
                continue;
            }
            {

                // The exact D +/- X (see preadder_sum_width). AD wraps rather than
                // saturating, so a sum that does not fit is a silent wrong answer --
                // this bound is the whole guard.
                int signed_sum_width = preadder_sum_width(preadd);

                // Cross-path: the other multiply operand is one of this adder's
                // own operands. A PREADD word would put it on ports A and B; an
                // XPATH word reads it once and the tile routes AD to the other
                // multiplier side. That port is left empty, and unsigned, so
                // dspv4_fit pads it with zeros rather than x.
                //
                // XPATH has add words only, and none with an ALU term. Any other
                // shape goes on to the PREADD words below.
                //
                // A constant has no wire, so it is never the shared operand.
                bool other_is_signal = !other.is_fully_const();
                bool shared_first = other_is_signal && sigmapper(other) == sigmapper(first_addend);
                bool shared_second = other_is_signal && !shared_first && sigmapper(other) == sigmapper(second_addend);
                if (shared_first || shared_second) {
                    SigSpec shared = shared_first ? first_addend : second_addend;
                    bool shared_signed = shared_first ? first_addend_signed : second_addend_signed;
                    SigSpec d_side = shared_first ? second_addend : first_addend;
                    bool d_side_signed = shared_first ? second_addend_signed : first_addend_signed;
                    bool d_fits = fits(GetSize(d_side), d_side_signed, DSPV4_D_WIDTH);
                    // XPATH_A: the shared operand on A, the sum to the 18-bit B side.
                    // XPATH_B: the shared operand on B, the sum to the 32-bit A side.
                    bool xpath_word = st.add == nullptr && !preadd_is_sub && d_fits;
                    bool xpath_a = xpath_word && signed_sum_width <= DSPV4_AD_B_WIDTH && fits(GetSize(shared), shared_signed, DSPV4_A_WIDTH);
                    bool xpath_b =
                      !xpath_a && xpath_word && signed_sum_width <= DSPV4_AD_A_WIDTH && fits(GetSize(shared), shared_signed, DSPV4_B_WIDTH);
                    if (xpath_a || xpath_b) {
                        mode_name = xpath_a ? "XPATH_A" : "XPATH_B";
                        if (xpath_a) {
                            ma = shared;
                            a_signed = shared_signed;
                            mb = SigSpec();
                            b_signed = false;
                        } else {
                            mb = shared;
                            b_signed = shared_signed;
                            ma = SigSpec();
                            a_signed = false;
                        }
                        md = d_side;
                        d_signed = d_side_signed;
                        padd_cell = preadd;
                        ad_flop_cell = ad_flop;
                        break;
                    }
                }

                // $add is commutative, so either operand can take the D port.
                // The two sides differ in width and in depth -- D is 27 bits
                // and one register stage, X is the A or B path with two -- so
                // the orientation is chosen: the one that fits, and of two that
                // fit, the one that absorbs more register stages. A tie keeps
                // the RTL's order.
                //
                // A subtract never swaps. The hardware computes D - X and has
                // no X - D (ffb preadder.v:21), so a swap would flip the sign.
                //
                // `keep_off_x`, when set, goes on D if the other order fits, even at the cost of a register stage.
                SigSpec d_operand, x_operand;
                bool d_operand_signed = false, x_operand_signed = false;
                auto orient = [&](int x_port, const SigSpec &keep_off_x) {
                    auto sides_fit = [&](const SigSpec &d, bool d_sgn, const SigSpec &x, bool x_sgn) {
                        return fits(GetSize(d), d_sgn, DSPV4_D_WIDTH) && fits(GetSize(x), x_sgn, x_port);
                    };
                    // Asked of collect_flops itself, with this cell's seed, so the
                    // order is chosen by what would really be absorbed.
                    Seed seed = cell_seed(mff_cell, ff_cell);
                    auto stages_absorbed = [&](const SigSpec &d, const SigSpec &x) {
                        return GetSize(collect_flops(module, d, DSPV4_MAX_D_STAGES, seed, "D (order check)", st.mul).stage_flops) +
                               GetSize(collect_flops(module, x, DSPV4_MAX_OPERAND_STAGES, seed, "X (order check)", st.mul).stage_flops);
                    };
                    bool written_fits = sides_fit(first_addend, first_addend_signed, second_addend, second_addend_signed);
                    bool swapped_fits = sides_fit(second_addend, second_addend_signed, first_addend, first_addend_signed);
                    int written_stages = stages_absorbed(first_addend, second_addend);
                    int swapped_stages = stages_absorbed(second_addend, first_addend);
                    bool swapped_absorbs_more = swapped_stages > written_stages;
                    bool swap = !preadd_is_sub && swapped_fits && (!written_fits || swapped_absorbs_more);

                    chain_kept_on_d = nullptr;
                    bool other_order_fits = swap ? written_fits : swapped_fits;
                    bool keep_moves_off_x = !keep_off_x.empty() && !preadd_is_sub && other_order_fits &&
                                            sigmapper(swap ? first_addend : second_addend) == sigmapper(keep_off_x);
                    if (keep_moves_off_x) {
                        int stages_before = swap ? swapped_stages : written_stages;
                        swap = !swap;
                        if ((swap ? swapped_stages : written_stages) < stages_before)
                            chain_kept_on_d = "the shared cross-path operand takes D, which holds one register stage, to stay off "
                                              "ports A and B";
                    } else if (written_fits && !swap && swapped_absorbs_more)
                        chain_kept_on_d = preadd_is_sub ? "a subtract cannot swap its two-deep register chain off D, "
                                                          "which holds one stage (the DSP has D - X, not X - D)"
                                                        : "the two-deep register chain stays on D: the other operand "
                                                          "does not fit the port it would move to";
                    if (written_fits && swap)
                        log_debug("  %s: pre-adder operands swapped -- the deeper register chain goes on the side with two "
                                  "stages, D has one\n",
                                  log_id(st.mul));

                    d_operand = swap ? second_addend : first_addend;
                    d_operand_signed = swap ? second_addend_signed : first_addend_signed;
                    x_operand = swap ? first_addend : second_addend;
                    x_operand_signed = swap ? first_addend_signed : second_addend_signed;
                    return swap ? swapped_fits : written_fits;
                };

                // The mode name is (path, direction, back-end). The back-end is
                // whatever the ALU shape already classified as, and the direction
                // picks between the two rows the table carries for it.
                const char *preadd_mode_a = nullptr, *preadd_mode_b = nullptr;
                if (st.add == nullptr) {
                    preadd_mode_a = preadd_is_sub ? "PREADD_A_SUB_B" : "PREADD_A_MULT_B";
                    preadd_mode_b = preadd_is_sub ? "PREADD_B_SUB_A" : "PREADD_B_MULT_A";
                } else if (!strcmp(mode_name, "MULT_ADD_C")) {
                    preadd_mode_a = preadd_is_sub ? "PREADD_A_SUB_B_C" : "PREADD_A_MULT_B_C";
                    preadd_mode_b = preadd_is_sub ? "PREADD_B_SUB_A_C" : "PREADD_B_MULT_A_C";
                } else if (!strcmp(mode_name, "MULT_ACC")) {
                    preadd_mode_a = preadd_is_sub ? "PREADD_A_SUB_MACC" : "PREADD_A_MACC";
                    preadd_mode_b = preadd_is_sub ? "PREADD_B_SUB_MACC" : "PREADD_B_MACC";
                } else if (!strcmp(mode_name, "MULT_ACC_C")) {
                    preadd_mode_a = preadd_is_sub ? "PREADD_A_SUB_MACC_C" : "PREADD_A_MACC_C";
                    preadd_mode_b = preadd_is_sub ? "PREADD_B_SUB_MACC_C" : "PREADD_B_MACC_C";
                }

                if (preadd_mode_a == nullptr) {
                    refuse(preadd, "pre-adder: no control word for it with this ALU direction");
                    continue;
                }

                // The addend that overlaps the other multiply operand is kept off X; if both overlap, the one equal to it.
                SigSpec keep_off_x;
                if (!preadd_is_sub) {
                    bool first_overlaps = dspv4_operands_overlap(sigmapper, first_addend, other);
                    bool second_overlaps = dspv4_operands_overlap(sigmapper, second_addend, other);
                    if (first_overlaps != second_overlaps)
                        keep_off_x = first_overlaps ? first_addend : second_addend;
                    else if (first_overlaps && (shared_first || shared_second))
                        keep_off_x = shared_first ? first_addend : second_addend;
                }
                // With an ALU term, a placement that leaves the shared operand on X does not count as fitting.
                bool cross_path_alu = (shared_first || shared_second) && st.add != nullptr;
                bool shared_on_x = false;
                auto placed = [&](int x_port) {
                    if (!orient(x_port, keep_off_x))
                        return false;
                    if (cross_path_alu && sigmapper(x_operand) == sigmapper(other)) {
                        shared_on_x = true;
                        chain_kept_on_d = nullptr;
                        return false;
                    }
                    return true;
                };

                if (signed_sum_width <= DSPV4_AD_A_WIDTH && fits(GetSize(other), other_signed, DSPV4_B_WIDTH) && placed(DSPV4_A_WIDTH)) {
                    // The sum keeps all 32 bits of AD.
                    mode_name = preadd_mode_a;
                    ma = x_operand;
                    a_signed = x_operand_signed;
                    mb = other;
                    b_signed = other_signed;
                    md = d_operand;
                    d_signed = d_operand_signed;
                    padd_cell = preadd;
                    ad_flop_cell = ad_flop;
                    break;
                }
                if (signed_sum_width <= DSPV4_AD_B_WIDTH && fits(GetSize(other), other_signed, DSPV4_A_WIDTH) && placed(DSPV4_B_WIDTH)) {
                    // AD is truncated to 18 bits here, which is why this path is
                    // tried second and needs the tighter proof.
                    mode_name = preadd_mode_b;
                    mb = x_operand;
                    b_signed = x_operand_signed;
                    ma = other;
                    a_signed = other_signed;
                    md = d_operand;
                    d_signed = d_operand_signed;
                    padd_cell = preadd;
                    ad_flop_cell = ad_flop;
                    break;
                }
                if (shared_on_x) {
                    refuse(preadd, "pre-adder: no cross-path control word for it with an ALU term");
                    continue;
                }
                refuse(preadd, "pre-adder: its sum may exceed the multiplier port");
                log_debug("  %s: pre-adder not fused -- D +/- X needs %d bits, "
                          "which exceeds AD's %d on the A path and %d on the B "
                          "path once the other operand is placed\n",
                          log_id(st.mul), signed_sum_width, DSPV4_AD_A_WIDTH, DSPV4_AD_B_WIDTH);
            }
        }
        if (padd_cell != nullptr && chain_kept_on_d != nullptr)
            left_in_fabric.push_back(chain_kept_on_d);
        // One pre-adder per cell: when both multiply operands are sums, the
        // one not folded stays in fabric.
        if (padd_cell != nullptr && GetSize(preadd_candidates) == 2)
            left_in_fabric.push_back("a second pre-adder sum stays in fabric: the cell has one pre-adder");

        bool direct = fits(GetSize(ma), a_signed, DSPV4_A_WIDTH) && fits(GetSize(mb), b_signed, DSPV4_B_WIDTH);
        bool swapped = fits(GetSize(mb), b_signed, DSPV4_A_WIDTH) && fits(GetSize(ma), a_signed, DSPV4_B_WIDTH);
        if (padd_cell != nullptr) {
            // The pre-adder pinned which operand goes where -- the mode name
            // encodes it. Swapping now would move the sum off the port its mode
            // routes AD to.
            direct = true;
            swapped = false;
        }
        if (!direct && !swapped) {
            // Only mention the spare bit when it is actually what bit: saying
            // it for a signed x signed multiply sends the reader looking for a
            // signedness problem that is not there.
            bool unsigned_operand = !a_signed || !b_signed;
            log_debug("  %s: left soft -- %dx%d (%s x %s) does not fit the "
                      "%dx%d ports%s\n",
                      log_id(st.mul), GetSize(ma), GetSize(mb), a_signed ? "signed" : "unsigned", b_signed ? "signed" : "unsigned", DSPV4_A_WIDTH,
                      DSPV4_B_WIDTH,
                      unsigned_operand ? "; the multiplier is signed, so an unsigned operand "
                                         "needs a spare bit"
                                       : "");
            refuse(st.mul, stringf("multiply: %dx%d (%s x %s) does not fit the %dx%d ports%s", GetSize(ma), GetSize(mb),
                                   a_signed ? "signed" : "unsigned", b_signed ? "signed" : "unsigned", DSPV4_A_WIDTH, DSPV4_B_WIDTH,
                                   unsigned_operand ? "; an unsigned operand needs a spare bit" : ""));
            return false;
        }
        if (!direct || (swapped && GetSize(mb) > GetSize(ma))) {
            std::swap(ma, mb);
            std::swap(a_signed, b_signed);
        }

        const Dspv4Mode &m = dspv4_mode(mode_name);
        RTLIL::Cell *cell = module->addCell(owner_names ? dspv4_cell_name(module, st.mul) : NEW_ID, ID(QL_DSP4));
        dspv4_apply_mode(cell, m);
        if (owner_names && st.mul->has_attribute(ID(ql_owner)))
            cell->set_string_attribute(ID(ql_owner), st.mul->get_string_attribute(ID(ql_owner)));

        // C is the adder operand that is neither the product nor the
        // accumulator feedback. Where it comes from depends on the shape:
        //   MULT_ADD_C / MULT_SUB_C : `add`'s non-product operand
        //   MULT_ACC_C              : the free operand of whichever adder does
        //                             NOT hold the feedback -- `acc` for
        //                             `(a*b + p) + c`, `add` for `p + (a*b + c)`
        //   MULT_ACC                : no C at all; `add`'s other operand IS
        //                             the feedback
        //
        // Determined here rather than at the point of use because C's register
        // chain takes part in the absorption decision below.
        RTLIL::Cell *c_cell = nullptr;
        IdString c_port;
        if (acc_cell != nullptr) {
            c_cell = feedback_on_add ? acc_cell : st.add;
            c_port = feedback_on_add ? st.acc_ba : st.add_ba;
        } else if (st.add != nullptr && !feedback) {
            c_cell = st.add;
            c_port = st.add_ba;
        }
        SigSpec mc;
        bool c_signed = false;
        if (c_cell != nullptr) {
            mc = c_cell->getPort(c_port);
            c_signed = c_cell->getParam(c_port == ID::A ? ID::A_SIGNED : ID::B_SIGNED).as_bool();
            // A C operand wider than the port would be truncated by dspv4_fit,
            // which is a wrong answer rather than a missed optimisation. Refuse
            // the shape instead; the matcher then offers the bare multiply, so
            // the product still lands in a DSP and only the addition stays soft.
            if (GetSize(mc) > DSPV4_C_WIDTH) {
                log_debug("  %s: not fused -- %d-bit C operand exceeds the "
                          "%d-bit C port\n",
                          log_id(st.mul), GetSize(mc), DSPV4_C_WIDTH);
                refuse(c_cell, stringf("adder: its %d-bit C operand exceeds the %d-bit C port", GetSize(mc), DSPV4_C_WIDTH));
                module->remove(cell);
                return false;
            }
            // C must not be a value this DSP is about to swallow. nusers counts
            // reader cells, not reader ports, so an adder reading the same wire on
            // both operands passes the fanout filters. Refusing costs the fusion,
            // not the multiply: pmgen offers the shape without the adder next.
            pool<SigBit> swallowed;
            auto swallow = [&](const SigSpec &sig) {
                for (auto bit : sigmapper(sig))
                    swallowed.insert(bit);
            };
            if (st.add != nullptr)
                swallow(st.mul->getPort(ID::Y));
            if (mff_cell != nullptr)
                swallow(mff_cell->getPort(ID::Q));
            if (acc_cell != nullptr)
                swallow(st.add->getPort(ID::Y));
            for (auto bit : sigmapper(mc))
                if (swallowed.count(bit)) {
                    log_debug("  %s: not fused -- the adder reads the absorbed "
                              "value on BOTH operands, so there is nothing left "
                              "to drive C\n",
                              log_id(st.mul));
                    refuse(c_cell, "adder: it reads the multiply's value on both operands, leaving nothing for C");
                    module->remove(cell);
                    return false;
                }
        }

        // Peel any extension the RTL applied, so the walk below can see the
        // flop behind it. Both the port value and its signedness are updated,
        // and dspv4_fit re-extends to the port width when the ports are set.
        ma = dspv4_strip_extension(ma, a_signed);
        mb = dspv4_strip_extension(mb, b_signed);
        if (padd_cell != nullptr)
            md = dspv4_strip_extension(md, d_signed);

        // T3.1 / T3.2 -- absorb the designer's registers.
        //
        // Each operand port has its OWN register stages inside the DSP:
        // AREG0/AREG1 for A, BREG0/BREG1 for B, a single CREG for C, and the
        // accumulator bank for P. dsp4_logical_map.v gates them in independent
        // generate blocks, so each port absorbs its own RTL depth and any
        // surplus stays in fabric. The DSP is not equalising delays -- it is
        // reproducing the relative delays the RTL asked for, so a design that
        // registers A and B twice and C once maps exactly, skew included.
        //
        // What the ports DO share is CLK and RSTN, so every absorbed chain has
        // to agree on both. Enables are per-port (CEA / CEB / CEC / CEP) and
        // need not agree -- but at most three distinct enable signals can reach
        // the cell, see the eviction loop below.
        int na = 0, nb = 0, nc = 0, nd = 0;
        FlopChain ca, cb, cc, cd;
        // The first chain that absorbed a stage, in port order. Only asked once
        // at least one has.
        auto first_absorbed_chain = [&]() -> const FlopChain & { return na > 0 ? ca : (nb > 0 ? cb : (nc > 0 ? cc : cd)); };
        {
            // CLK is shared by every bank, so the chains take the clock of the
            // register that already pins it: M, else the result register. RSTN
            // is shared with M but not with the result register -- the P bank
            // resets on ACCRSTN alone (ffb dsp4_top.v:399-414, and the arch's
            // lr_ff_acc) -- so only M seeds the chains' reset.
            Seed seed = cell_seed(mff_cell, ff_cell);
            ca = collect_flops(module, ma, DSPV4_MAX_OPERAND_STAGES, seed, "A", st.mul);
            record_walk(ca);
            cb = collect_flops(module, mb, DSPV4_MAX_OPERAND_STAGES, seed, "B", st.mul);
            record_walk(cb);
            // The D port exists only when the pre-adder folded. Its bank is one
            // stage deep. An add has already swapped a deeper chain onto the
            // two-stage side; what is still deeper here keeps the surplus in
            // fabric -- the same rule C already follows.
            if (padd_cell != nullptr) {
                cd = collect_flops(module, md, DSPV4_MAX_D_STAGES, seed, "D", st.mul);
                record_walk(cd);
            }
            if (c_cell != nullptr) {
                cc = collect_flops(module, mc, DSPV4_MAX_C_STAGES, seed, "C", st.mul);
                record_walk(cc);
                // A flop on the C path whose D is this shape's OWN result is
                // the accumulator feedback, not an independent C operand.
                // pmgen offers the match without the output flop too, and on
                // that branch `feedback` is false, so an accumulator looks
                // exactly like a plain add of a registered value. Absorbing it
                // deletes the register the design accumulates into and leaves
                // the output undriven -- the whole design then sweeps away as
                // dead logic, which synthesis reports as success.
                for (auto &st_f : cc.stage_flops) {
                    bool feedback = false;
                    for (auto f : st_f)
                        if (sigmapper(f->getPort(ID::D)) == sigmapper(dsp_result))
                            feedback = true;
                    if (feedback) {
                        cc.stage_flops.clear();
                        cc.stage_d.clear();
                        break;
                    }
                }
            }
            na = GetSize(ca.stage_flops);
            nb = GetSize(cb.stage_flops);
            nc = GetSize(cc.stage_flops);
            nd = GetSize(cd.stage_flops);

            // Shared CLK and RSTN: a chain that disagrees with another absorbed
            // chain on either cannot go in. Compared as raw signal plus
            // polarity, never as resolved inverter outputs -- comparing those
            // is what once made every active-high reset absorb nothing.
            auto agrees = [&](const FlopChain &x, const FlopChain &y) {
                return same(x.clk, y.clk) && same(x.arst, y.arst) && x.arst_inv == y.arst_inv;
            };
            auto give_up = [&](int &n, const char *port, const char *other) {
                log_debug("  %s: %s registers left in fabric -- their clock or "
                          "reset differs from the %s chain's\n",
                          log_id(st.mul), port, other);
                left_in_fabric.push_back(stringf("%s register chain given up: its clock or reset differs from the %s chain's", port, other));
                n = 0;
            };
            if (na > 0 && nb > 0 && !agrees(ca, cb))
                give_up(nb, "B", "A");
            if (nc > 0 && na > 0 && !agrees(ca, cc))
                give_up(nc, "C", "A");
            if (nc > 0 && nb > 0 && !agrees(cb, cc))
                give_up(nc, "C", "B");
            if (nd > 0 && na > 0 && !agrees(ca, cd))
                give_up(nd, "D", "A");
            if (nd > 0 && nb > 0 && !agrees(cb, cd))
                give_up(nd, "D", "B");
            if (nd > 0 && nc > 0 && !agrees(cc, cd))
                give_up(nd, "D", "C");

            // M shares CLK and RSTN with the operand banks, so it has to agree
            // with whichever chains survived. Every chain is seeded from M, so
            // one that disagrees stalls in collect_flops and never gets here --
            // this is the guard for when that stops being true.
            //
            // M cannot be dropped on its own: the adder (or, in the two-stage
            // output shape, the P register) reads its Q, so the cell would
            // compute the unregistered product one cycle early. Refuse the fold
            // instead, as for any M register that cannot go in; the matcher
            // then offers a shape without M.
            if (mff_cell != nullptr && (na > 0 || nb > 0 || nc > 0 || nd > 0)) {
                const FlopChain &any = first_absorbed_chain();
                FlopReset m_reset = flop_reset(mff_cell);
                if (!same(any.clk, mff_cell->getPort(ID(CLK))) || !same(any.arst, m_reset.signal) || any.arst_inv != m_reset.active_high) {
                    log_debug("  %s: not fused -- the M register's clock or reset "
                              "differs from an operand chain's, and the next "
                              "stage reads the M register\n",
                              log_id(st.mul));
                    refuse(st.add, "adder: it reads an M register whose clock or reset differs from an operand chain's");
                    refuse_register(mff_cell, "its clock or reset differs from an operand chain's");
                    module->remove(cell);
                    return false;
                }
            }
        }

        // Clock-enable crossbar. The tile feeds all five CE pins from a 3-input
        // mux (vpr.xml: `complete` on dsp.IC0[0..2] -> cea/ceb/cec/ced/cep), so
        // a fourth distinct enable has nowhere to route. ffb 4.2.5 records it as
        // a DRC because the mux sits outside the DSP RTL.
        //
        // Give up the narrowest port first: a wider port saves more fabric
        // flops, so it is the one worth keeping. Eviction is per-port and
        // all-or-nothing -- dropping one stage of a two-deep port still needs
        // that port's enable, so it saves no slot.
        //
        // P is never evicted. In a feedback mode the techmap rejects the cell
        // outright when USES_P && !PREG, so giving up the accumulator does not
        // move a flop to fabric -- it makes the whole multiply soft. Its 50-bit
        // width would put it last anyway; this makes that explicit.
        {
            auto distinct_enables = [&]() {
                std::vector<SigSpec> seen;
                // A tied-high enable is not free: it takes one of the crossbar's
                // three inputs like a signal does. Every constant is the same
                // net, so all of them together count once.
                auto note = [&](const SigSpec &sig) {
                    SigSpec net = sig.is_fully_const() ? SigSpec(State::S1) : sig;
                    for (auto &t : seen)
                        if (t == net)
                            return;
                    seen.push_back(net);
                };
                if (na > 0)
                    note(ca.en);
                if (nb > 0)
                    note(cb.en);
                if (nc > 0)
                    note(cc.en);
                if (nd > 0)
                    note(cd.en);
                if (ff_cell != nullptr)
                    note(ff_cell->hasPort(ID(EN)) ? ff_cell->getPort(ID(EN)) : SigSpec(State::S1));
                return GetSize(seen);
            };
            // Narrowest first: B (18), D (27), A (32), C (50). P (50) is not a
            // candidate.
            struct Evictee {
                int *n;
                const char *name;
                int width;
            };
            const Evictee order[] = {
              {&nb, "B", DSPV4_B_WIDTH},
              {&nd, "D", DSPV4_D_WIDTH},
              {&na, "A", DSPV4_A_WIDTH},
              {&nc, "C", DSPV4_C_WIDTH},
            };
            for (auto &e : order) {
                if (distinct_enables() <= DSPV4_MAX_CE_SIGNALS)
                    break;
                if (*e.n == 0)
                    continue;
                // Giving up a port whose enable another port shares, or whose
                // enable is a constant another port also uses, frees no slot.
                int before = distinct_enables(), kept_n = *e.n;
                *e.n = 0;
                if (distinct_enables() >= before) {
                    *e.n = kept_n;
                    continue;
                }
                *e.n = kept_n;
                log_debug("  %s: %s registers left in fabric -- the cell would "
                          "need more than %d distinct clock enables, and %s is "
                          "the narrowest port at %d bits\n",
                          log_id(st.mul), e.name, DSPV4_MAX_CE_SIGNALS, e.name, e.width);
                left_in_fabric.push_back(
                  stringf("%s register chain given up: the cell would need more than %d clock enables", e.name, DSPV4_MAX_CE_SIGNALS));
                *e.n = 0;
            }
        }

        // Can the pre-adder's output register go in the AD bank? Decided here,
        // before any port is wired, because refusing means dropping the whole
        // cell -- and by the time the ports are set we have already made a
        // wire for P and inverters for the enables, which would be left behind
        // as orphans. opt_clean sweeps them, but -no_opt does not.
        //
        // QL_DSP4_AD_DFFR_32 is (D, R, clk): R is the cell-wide sync reset
        // RSTN, shared with the A, B, C, D and M banks (ffb preadd_path.v:123),
        // and there is no enable. So the AD flop's reset -- or its lack of one
        // -- is RSTN for the whole cell, and every other register on RSTN has to
        // reset the same way. One that does not would be reset on a signal, or
        // a level, its RTL never asked for -- silently, since the netlist still
        // packs and routes. The P bank is not on RSTN; it has ACCRSTN.
        //
        // Refusing drops this offer, not necessarily this flop. pmgen varies
        // its last optional match first, so when the clash is with the result
        // register's clock, the next offer keeps this flop and drops the result
        // register -- 49 fabric cells against 51 the other way on the `cr`
        // shape in dspv4_preadd_adreg_evict. When every offer with this flop is
        // refused, it ends up an ordinary operand register, or in fabric.
        if (ad_flop_cell != nullptr) {
            FlopReset ad_reset = flop_reset(ad_flop_cell);
            auto resets_like_ad = [&](const SigSpec &rst, bool rst_inv) { return same(rst, ad_reset.signal) && rst_inv == ad_reset.active_high; };

            FlopReset m_reset = flop_reset(mff_cell);

            const char *refusal = nullptr;
            if (ad_flop_cell->hasPort(ID(SRST)) && !ad_flop_cell->getParam(ID(SRST_VALUE)).is_fully_zero())
                refusal = "it resets to a non-zero value, and the bank resets to zero";
            // The M register cannot be given up the way a chain can: the adder
            // reads its Q, so leaving it behind refuses the whole fusion.
            else if (mff_cell != nullptr && !resets_like_ad(m_reset.signal, m_reset.active_high))
                refusal = "the M register resets differently, and both banks take RSTN";

            // A chain that resets differently can be given up instead. Those
            // registers go back to fabric, which is where they end up anyway
            // when we refuse the pre-adder and the matcher re-offers without
            // it -- so this costs no flops and keeps the adder out of fabric.
            if (refusal == nullptr)
                for (auto *n : {&na, &nb, &nc, &nd}) {
                    const FlopChain &c = n == &na ? ca : (n == &nb ? cb : (n == &nc ? cc : cd));
                    const char *port = n == &na ? "A" : (n == &nb ? "B" : (n == &nc ? "C" : "D"));
                    if (*n > 0 && !resets_like_ad(c.arst, c.arst_inv)) {
                        log_debug("  %s: giving up the %s register chain so the "
                                  "pre-adder can keep the AD bank -- it resets "
                                  "differently, and both take RSTN\n",
                                  log_id(st.mul), port);
                        left_in_fabric.push_back(
                          stringf("%s register chain given up: it resets differently from the AD register, and both take RSTN", port));
                        *n = 0;
                    }
                }

            SigSpec cell_clk;
            if (na > 0 || nb > 0 || nc > 0 || nd > 0)
                cell_clk = first_absorbed_chain().clk;
            else if (mff_cell != nullptr)
                cell_clk = mff_cell->getPort(ID(CLK));
            else if (ff_cell != nullptr)
                cell_clk = ff_cell->getPort(ID(CLK));

            bool clock_clash = false;
            if (refusal == nullptr && GetSize(cell_clk) != 0 && !same(cell_clk, ad_flop_cell->getPort(ID(CLK)))) {
                refusal = "its clock differs from the rest of the cell's";
                clock_clash = true;
            }
            if (refusal == nullptr && dspv4_flop_attrs_block(ad_flop_cell))
                refusal = "it carries keep or a non-zero init";
            if (refusal == nullptr && dspv4_sig_kept(ad_flop_cell->getPort(ID::Q)))
                refusal = "its output is marked keep";
            if (refusal != nullptr) {
                log_debug("  %s: not fused -- the pre-adder's output register "
                          "cannot go in the AD bank (%s)\n",
                          log_id(st.mul), refusal);
                refuse(padd_cell, std::string("pre-adder: its output register cannot go in the AD bank: ") + refusal);
                // Only a clock clash with the result register is solved by
                // leaving that register out; the next offer then takes the AD
                // register without it.
                if (clock_clash && ff_cell != nullptr && !same(ff_cell->getPort(ID(CLK)), ad_flop_cell->getPort(ID(CLK))))
                    ad_rival[ff_cell] = ad_flop_cell;
                module->remove(cell);
                return false;
            }
        }

        if (na > 0)
            ma = ca.stage_d[na - 1];
        if (nb > 0)
            mb = cb.stage_d[nb - 1];

        cell->setPort(ID::A, dspv4_fit(module, ma, DSPV4_A_WIDTH, a_signed));
        cell->setPort(ID::B, dspv4_fit(module, mb, DSPV4_B_WIDTH, b_signed));

        // With a flop absorbed the DSP drives its Q directly; the
        // combinational result never appears in the netlist at all.
        SigSpec result = ff_cell != nullptr ? ff_cell->getPort(ID::Q) : dsp_result;

        if (c_cell != nullptr) {
            if (nc > 0)
                mc = cc.stage_d[nc - 1];
            cell->setPort(ID(C), dspv4_fit(module, mc, DSPV4_C_WIDTH, c_signed));
        }

        // The pre-adder's two register banks. DREG sits in front of it on the D
        // operand, ADREG behind it on its result; both are a single stage, so
        // they are plain flags rather than the (n >= 2, n >= 1) pair the
        // two-stage operand ports use. Stated rather than defaulted -- an
        // unstated register parameter is a silent default.
        if (padd_cell != nullptr) {
            if (nd > 0)
                md = cd.stage_d[nd - 1];
            cell->setPort(ID(D), dspv4_fit(module, md, DSPV4_D_WIDTH, d_signed));
            cell->setParam(ID(DREG), RTLIL::Const(nd >= 1 ? 1 : 0, 1));
            cell->setParam(ID(ADREG), RTLIL::Const(ad_flop_cell != nullptr ? 1 : 0, 1));
        }

        cell->setPort(ID(P), dspv4_wide_out(module, result, DSPV4_P_WIDTH));

        // Operand register stages. The encoding is the bridge's
        // (ql-dspv2-to-dspv4.cc set_reg_params): stage count n maps to
        // (REG0, REG1) = (n >= 2, n >= 1). Emitting (1,0) would be the trap the
        // plan warns about -- it reads as delay 0, not 1 -- and this form never
        // produces it.
        cell->setParam(ID(AREG0), RTLIL::Const(na >= 2 ? 1 : 0, 1));
        cell->setParam(ID(AREG1), RTLIL::Const(na >= 1 ? 1 : 0, 1));
        cell->setParam(ID(BREG0), RTLIL::Const(nb >= 2 ? 1 : 0, 1));
        cell->setParam(ID(BREG1), RTLIL::Const(nb >= 1 ? 1 : 0, 1));
        // C has a single stage, so it is a plain flag rather than the
        // (n >= 2, n >= 1) pair the two-stage ports use.
        cell->setParam(ID(CREG), RTLIL::Const(nc >= 1 ? 1 : 0, 1));

        // PREG covers both absorbed shapes: the accumulator needs it because
        // CR-5 says a mode feeding P back without it closes a combinational
        // loop through the ALU in dsp4_top, and the pipeline register needs it
        // because it *is* the register. USE_PREG in the techmap then routes P
        // out of the accumulator flops either way.
        cell->setParam(ID(PREG), RTLIL::Const(ff_cell != nullptr ? 1 : 0, 1));

        // MREG: the flop between the multiply and the ALU. The techmap gives it
        // a real M/MV/MK bank whenever the ALU has an input other than the
        // multiplier's own U/V -- which is always true here, because mff_cell is
        // only kept when an adder matched, so Z or W carries C. A lone MREG on a
        // plain multiply would be folded onto P instead, which is why the bare
        // product register goes through PREG (ff_cell) rather than this.
        cell->setParam(ID(MREG), RTLIL::Const(mff_cell != nullptr ? 1 : 0, 1));

        // Clock enables and resets default to inactive. ARSTN/RSTN/ACCRSTN are
        // active-low, so 1 means "not resetting".
        for (auto id : {ID(CEA), ID(CEB), ID(CEC), ID(CED), ID(CEP)})
            cell->setPort(id, SigSpec(State::S1));
        for (auto id : {ID(ARSTN), ID(RSTN), ID(ACCRSTN)})
            cell->setPort(id, SigSpec(State::S1));

        // A DSP with absorbed operand registers needs a clock even when no
        // output flop was absorbed, and per-port enables for the stages that
        // moved in.
        // A DSP with absorbed operand registers needs a clock even when no
        // output flop was absorbed, and a per-port enable for each stage that
        // moved in. RSTN is shared, so it comes from whichever absorbed chain
        // is present -- they were required to agree above.
        if (na > 0 || nb > 0 || nc > 0 || nd > 0) {
            const FlopChain &any = first_absorbed_chain();
            cell->setPort(ID(CLK), any.clk);
            if (na > 0)
                cell->setPort(ID(CEA), resolve(module, ca.en, ca.en_inv));
            if (nb > 0)
                cell->setPort(ID(CEB), resolve(module, cb.en, cb.en_inv));
            if (nc > 0)
                cell->setPort(ID(CEC), resolve(module, cc.en, cc.en_inv));
            if (nd > 0)
                cell->setPort(ID(CED), resolve(module, cd.en, cd.en_inv));
            if (any.arst != SigSpec(State::S1))
                cell->setPort(ID(RSTN), resolve(module, any.arst, any.arst_inv));
        }

        // The M register may be the only one absorbed -- no operand chains, no
        // output flop -- and it still needs CLK, plus RSTN if it resets. When a
        // chain or the output flop is also present these were set above from a
        // source the M register was required to agree with, so writing them
        // again is a no-op rather than a conflict.
        if (mff_cell != nullptr) {
            cell->setPort(ID(CLK), mff_cell->getPort(ID(CLK)));
            if (mff_cell->hasPort(ID(SRST))) {
                FlopReset m_reset = flop_reset(mff_cell);
                SigSpec srst = m_reset.signal;
                // RSTN is active-low.
                if (m_reset.active_high)
                    srst = module->Not(NEW_ID, srst);
                cell->setPort(ID(RSTN), srst);
            }
        }

        if (ff_cell != nullptr) {
            cell->setPort(ID(CLK), ff_cell->getPort(ID(CLK)));

            // Clock enable. CEP is active-high (the leaf is `else if (E) Q <= D`),
            // so an active-low $dffe enable has to be inverted rather than
            // wired straight through.
            if (ff_cell->hasPort(ID(EN)))
                cell->setPort(ID(CEP), resolve(module, ff_cell->getPort(ID(EN)), !ff_cell->getParam(ID(EN_POLARITY)).as_bool()));

            // Synchronous reset. The accumulator bank takes .R(ACCRSTN) -- its
            // own pin, separate from the RSTN the operand banks use -- and the
            // leaf is `always @(posedge clk) if (!R) Q <= 0`: synchronous,
            // active-low, resetting to zero. Because ACCRSTN is separate, the
            // output register's reset does not have to match the operand
            // chains'. An $sdff whose reset value is not zero cannot be
            // expressed, so it stays soft rather than resetting to the wrong
            // value.
            if (ff_cell->hasPort(ID(SRST))) {
                if (!ff_cell->getParam(ID(SRST_VALUE)).is_fully_zero()) {
                    log_debug("  %s: not fused -- absorbed flop resets to a "
                              "non-zero value, which the DSP cannot express\n",
                              log_id(st.mul));
                    refuse_register(ff_cell, "it resets to a non-zero value, and the P bank resets to zero");
                    module->remove(cell);
                    return false;
                }
                FlopReset p_reset = flop_reset(ff_cell);
                SigSpec srst = p_reset.signal;
                // ACCRSTN is active-low.
                if (p_reset.active_high)
                    srst = module->Not(NEW_ID, srst);
                cell->setPort(ID(ACCRSTN), srst);
            }
        }

        // The AD bank, last because it is the one register that cannot bring
        // its own controls. QL_DSP4_AD_DFFR_32 is (D, R, clk): R is the
        // cell-wide RSTN, and there is no enable. Every chain and the M
        // register were made to reset the same way above, so RSTN is still
        // tied off here only when the AD flop is the one register on it.
        if (ad_flop_cell != nullptr) {
            cell->setPort(ID(CLK), ad_flop_cell->getPort(ID(CLK)));
            if (ad_flop_cell->hasPort(ID(SRST)) && cell->getPort(ID(RSTN)) == SigSpec(State::S1)) {
                FlopReset ad_reset = flop_reset(ad_flop_cell);
                // RSTN is active-low.
                cell->setPort(ID(RSTN), resolve(module, ad_reset.signal, ad_reset.active_high));
            }
        }

        // Counted here rather than where they were decided: everything above
        // can still refuse, and a mode or a register counted for a cell that
        // was then removed appears in the summary as a fold that never
        // happened. The tests assert those lines, so they have to mean what
        // they say.
        mode_count[mode_name]++;
        emitted_this_run.insert(cell);
        result_bits_of[cell] = GetSize(result);
        mode_name_of[cell] = mode_name;
        for (auto &reason : left_in_fabric)
            note_stall(st.mul, reason);
        for (auto &reason : walk_counts)
            absorb_stall[reason]++;
        absorb_end_none += walk_end_none;
        absorb_end_exhausted += walk_end_exhausted;
        if (ad_flop_cell != nullptr)
            ad_reg_taken.insert(ad_flop_cell);
        // Name the register on the result that this DSP is not taking, whether
        // the pattern rejected it or the checks above did. Without this the flop
        // just appears in fabric while the log talks about operand chains -- the
        // silent QoR loss IN-7 exists to prevent. Two shapes reach here: a
        // register the pattern never offered, and a further stage behind one
        // already absorbed, which the DSP has no bank for. dsp_multacc_regout
        // leaves 36 bits the second way. Named here, where the fold is certain:
        // an offer refused later would name a register for a cell never built.
        RTLIL::Cell *stranded = ff_cell == nullptr ? register_on(dsp_result) : register_on(ff_cell->getPort(ID::Q));
        if (stranded != nullptr && stranded != ff_cell)
            refuse_register(stranded, ff_cell == nullptr ? why_not_in_p(stranded, dsp_result) : "the DSP has no register stage after P");
        // Every register this cell took, not just the operand ones: M, AD and
        // the P stages are absorbed the same way and belong in the same total.
        absorbed_regs += na + nb + nc + nd + (mff_cell != nullptr ? 1 : 0) + (ad_flop_cell != nullptr ? 1 : 0) + (ff_cell != nullptr ? 1 : 0) +
                         (ff2_cell != nullptr ? 1 : 0);

        if (verbose)
            log("  %s.%s -> %s (%dx%d)\n", log_id(module), log_id(st.mul), mode_name, GetSize(ma), GetSize(mb));

        // Absorb the matched cells. pm.autoremove marks them so the matcher
        // does not hand them out again.
        pm.autoremove(st.mul);
        if (st.add)
            pm.autoremove(st.add);
        // Only if it actually folded. Removing a cell whose value the DSP
        // does not compute leaves a net undriven.
        if (padd_cell)
            pm.autoremove(padd_cell);
        if (ad_flop_cell) {
            pm.autoremove(ad_flop_cell);
            // Same reason as the M register below: autoremove is deferred to the
            // matcher's destructor, so this flop is still in the module -- and
            // still reachable by a later match's operand walk -- until then.
            absorbed.insert(ad_flop_cell);
        }
        if (mff_cell) {
            pm.autoremove(mff_cell);
            // Same reason as the output flop below: autoremove is deferred to the
            // matcher's destructor, so this cell is still in the module -- and
            // still reachable by a later match's operand or C walk -- until then.
            // Recording it stops a second claim and the double module->remove()
            // that follows.
            absorbed.insert(mff_cell);
        }
        if (acc_cell)
            pm.autoremove(acc_cell);
        if (ff_cell) {
            pm.autoremove(ff_cell);
            // autoremove is DEFERRED to the matcher's destructor, so this flop
            // is still in the module -- and still in flop_by_q -- while later
            // matches are processed. Without recording it, a subsequent DSP's
            // operand or C chain walks into it, queues it in pending_removal,
            // and it gets removed twice: once by us and once by the destructor.
            // That is a segfault, and C absorption is what made the chains
            // reach far enough back to hit it.
            absorbed.insert(ff_cell);
        }
        // Operand flops are not part of the pmgen match, so autoremove does not
        // know about them. Deleting them here would pull cells out from under a
        // matcher that is still iterating, so they are queued and removed once
        // the run finishes. Recording them also stops a second DSP claiming the
        // same flop before the queue is drained.
        // Queue once per flop. Two chains claiming the same flop is already
        // prevented by the sole-reader guard in collect_flops -- a register
        // feeding both operands has three readers and stops the walk -- but a
        // duplicate here would be a double module->remove(), so check anyway.
        auto claim = [&](RTLIL::Cell *f, bool copy_dsp_reg) {
            // A copy, not a move: the original has to survive for its other
            // readers, so it goes to the userless sweep instead of straight to
            // removal. Whether this is a copy is a property of the CHAIN -- see
            // FlopChain::shared.
            if (copy_dsp_reg) {
                absorbed.insert(f);
                shared_claimed.insert(f);
                return;
            }
            if (absorbed.count(f))
                return;
            absorbed.insert(f);
            pending_removal.push_back(f);
        };
        // A stage can be several flops wide, so claim each flop of each absorbed
        // stage rather than one per stage.
        auto claim_stages = [&](const FlopChain &c, int n) {
            for (int i = 0; i < n; i++)
                for (auto f : c.stage_flops[i])
                    claim(f, c.copy_dsp_reg);
        };
        claim_stages(ca, na);
        claim_stages(cb, nb);
        claim_stages(cc, nc);
        claim_stages(cd, nd);
        return true;
    }

    // ---- Duplicate accumulator loops ------------------------------------
    //
    // Two registers accumulating the same value in the same shape are one
    // register. A design instantiating several accumulator variants over one
    // shared operand pair ends up with `out <= out + a*b` beside
    // `acc <= acc + a*b`: same clock, same reset, same reset value, same next
    // state. Both loops read the one product opt_merge left behind, so the
    // product has two accumulator readers and the fan-out guards refuse both --
    // correctly, because unlike an operand register an accumulator cannot be
    // copied. Its value is its own history. The adders and the registers land
    // in fabric instead: dsp_multacc_wrap_shared kept 216 sdffre and 144
    // adder_carry where Synplify kept 72 and none.
    //
    // opt_merge cannot collapse the pair. Its CSE asks whether the two adders
    // have equal inputs, and they do not -- each reads its own flop's Q. The
    // adders are equal once the flops are known equal, and the flops are equal
    // once the adders are: a circle no syntactic comparison breaks. Measured on
    // that design, opt_merge, opt_merge -share_all, opt -full and opt_merge run
    // twice all take the four $mul down to two and leave all four $add and both
    // accumulator pairs standing.
    //
    // Induction breaks it, which is why this lives here and not in opt. Each
    // loop is keyed on its next-state function with the flop's own Q left OUT:
    // the adder's shape, and the operand that is not the feedback. Two loops
    // with the same key have the same next state GIVEN that the registers are
    // already equal. The rest of the key is the base case -- one common
    // synchronous reset to one common value, and one common power-up value --
    // which makes them equal to begin with. Both halves are load-bearing: the
    // step on its own proves only that two accumulators stay however far apart
    // they started, so a pair with no reset is refused rather than merged.

    // One accumulator loop: a flop whose D is an add or subtract of its own Q
    // and one other operand.
    struct AccLoop {
        RTLIL::Cell *ff;
        RTLIL::Cell *alu_addend;
    };

    // The power-up value of a flop's Q, rendered LSB first, one bit at a time.
    // Not assembled from each chunk's as_string(): chunks run LSB first while
    // the bits inside one print MSB first, so a Q held in one 2-bit wire and a Q
    // held in two 1-bit wires can render the same "10" from opposite power-up
    // states -- a false match on the half of the key that carries the base case.
    static std::string flop_init(RTLIL::Cell *ff)
    {
        std::string init;
        for (auto bit : ff->getPort(ID::Q)) {
            RTLIL::State v = State::Sx;
            if (bit.wire != nullptr) {
                auto it = bit.wire->attributes.find(ID::init);
                if (it != bit.wire->attributes.end() && bit.offset < GetSize(it->second))
                    v = it->second[bit.offset];
            }
            init += RTLIL::Const(v).as_string();
        }
        return init;
    }

    // Merge accumulator loops that are provably the same register. Returns how
    // many loops were removed.
    int merge_accumulators(RTLIL::Module *module)
    {
        int removed = 0;
        bool again = true;
        // To a fixpoint. A pair whose shared operand is computed from another
        // pair of accumulators keys differently until that pair is merged, and
        // identically once it is.
        while (again) {
            again = false;
            SigMap sm(module);

            // Driver plus readers with a module output counted as a reader,
            // the convention sig_users() uses. Tallied here rather than read
            // from bit_users because this merge runs before index_module() and
            // rewrites the module on every iteration.
            dict<SigBit, int> users;
            dict<SigBit, RTLIL::Cell *> driver;
            for (auto cell : module->cells())
                for (auto &conn : cell->connections()) {
                    for (auto bit : sm(conn.second))
                        users[bit]++;
                    if (cell->output(conn.first))
                        for (auto bit : sm(conn.second))
                            driver[bit] = cell;
                }
            for (auto wire : module->wires())
                if (wire->port_output)
                    for (auto bit : sm(wire))
                        users[bit]++;
            auto worst_users = [&](const SigSpec &sig) {
                int worst = 0;
                for (auto bit : sm(sig))
                    if (users.count(bit))
                        worst = std::max(worst, users.at(bit));
                return worst;
            };

            // Every flop carrying the loop SHAPE, keyed before any guard runs.
            // The guards below report a refusal only when some other loop shares
            // the step key, so a design with a single accumulator says nothing --
            // there was nothing to merge it with, and a refusal nobody could act
            // on is the noise that buried the absorption stalls.
            struct Cand {
                AccLoop loop;
                std::string step, base;
            };
            std::vector<Cand> cands;
            std::map<std::string, int> step_count;

            for (auto ff : module->cells()) {
                // The four shapes index_module() accepts. $dff and $dffe are
                // here so the missing-reset refusal below can name them, not
                // because they can be merged.
                if (!ff->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe)))
                    continue;
                SigSpec q = sm(ff->getPort(ID::Q));
                SigSpec d = sm(ff->getPort(ID::D));
                if (GetSize(d) == 0)
                    continue;
                auto dr = driver.find(d[0]);
                if (dr == driver.end())
                    continue;
                RTLIL::Cell *alu_addend = dr->second;
                if (!alu_addend->type.in(ID($add), ID($sub)))
                    continue;
                // The whole of D has to be the sum and the whole of one operand
                // has to be Q. A partial or sign-padded match is a different
                // function of a different value, and this comparison is not
                // enough to prove two of those equal.
                if (sm(alu_addend->getPort(ID::Y)) != d)
                    continue;
                IdString fb;
                if (sm(alu_addend->getPort(ID::A)) == q)
                    fb = ID::A;
                else if (sm(alu_addend->getPort(ID::B)) == q)
                    fb = ID::B;
                else
                    continue;

                Cand c;
                c.loop.ff = ff;
                c.loop.alu_addend = alu_addend;
                // Which port the feedback sits on is part of the key rather
                // than normalised away. $sub does not commute, and taking
                // `out - a*b` for `a*b - out` is a sign error no structural
                // check downstream would see. $add does commute, so a commuted
                // pair is refused where it could have been merged; none of the
                // dsp shapes writes one, and guessing costs more than it saves.
                c.step = alu_addend->type.str();
                c.step += fb == ID::A ? "|fbA|" : "|fbB|";
                for (auto p : {ID::A_WIDTH, ID::B_WIDTH, ID::Y_WIDTH, ID::A_SIGNED, ID::B_SIGNED})
                    c.step += stringf("%d|", alu_addend->getParam(p).as_int());
                c.step += log_signal(sm(alu_addend->getPort(fb == ID::A ? ID::B : ID::A)));
                c.step += "|";
                c.step += ff->type.str();
                c.step += stringf("|%d|%d|", GetSize(q), ff->getParam(ID(CLK_POLARITY)).as_bool());
                c.step += log_signal(sm(ff->getPort(ID(CLK))));
                if (ff->hasPort(ID(EN))) {
                    c.step += "|";
                    c.step += log_signal(sm(ff->getPort(ID(EN))));
                    c.step += stringf("|%d", ff->getParam(ID(EN_POLARITY)).as_bool());
                }
                if (ff->hasPort(ID(SRST))) {
                    c.base += log_signal(sm(ff->getPort(ID(SRST))));
                    c.base += stringf("|%d|", ff->getParam(ID(SRST_POLARITY)).as_bool());
                    // The reset VALUE only has to be common, not zero. The DSP
                    // needs zero to hold the accumulator in its own bank, and
                    // ff_cell's guard says so where that matters; two registers
                    // clearing to the same non-zero value are still one
                    // register, and refusing them here would cost the fabric
                    // adder as well as the flop.
                    c.base += ff->getParam(ID(SRST_VALUE)).as_string();
                }
                c.base += "|";
                c.base += flop_init(ff);
                cands.push_back(c);
                step_count[c.step]++;
            }

            // Survivors of the guards, grouped by the full key, and counted
            // by step key on their own: a loop whose only same-next-state peer
            // was refused above has already had that refusal reported, and
            // saying "the reset differs" about it as well would name the wrong
            // guard.
            std::map<std::string, std::vector<Cand>> groups;
            std::map<std::string, int> step_kept;
            for (auto &c : cands) {
                int peers = step_count.at(c.step) - 1;
                const char *why = nullptr;
                // Merging deletes one flop and one adder, so `keep` on either
                // has to refuse: the attribute asks for precisely the net the
                // merge removes.
                if (dspv4_flop_attrs_block(c.loop.ff))
                    why = "the flop carries keep or a non-zero power-up value";
                else if (c.loop.alu_addend->get_bool_attribute(ID::keep))
                    why = "the adder is marked keep";
                // The sum goes with its adder, so this flop has to be its only
                // reader.
                else if (worst_users(c.loop.alu_addend->getPort(ID::Y)) > 2)
                    why = "the sum has another reader, which would lose its "
                          "driver along with the adder";
                // A missing reset is not a detail to wave through. Two
                // accumulators with the same next state stay exactly as far
                // apart as they powered up, forever: the step holds and the base
                // case does not, and a SAT induction proof fails on this and
                // nothing else.
                else if (!c.loop.ff->hasPort(ID(SRST)))
                    why = "the flop has no synchronous reset, so the two "
                          "registers are equal only if they powered up equal";
                if (why != nullptr) {
                    if (peers > 0)
                        log_debug("  %s: accumulator not merged with %d loop(s) "
                                  "having the same next state -- %s\n",
                                  log_id(c.loop.ff), peers, why);
                    continue;
                }
                groups[c.step + "||" + c.base].push_back(c);
                step_kept[c.step]++;
            }

            for (auto &g : groups) {
                std::vector<Cand> &loops = g.second;
                if (GetSize(loops) < 2) {
                    int peers = step_kept.at(loops[0].step) - 1;
                    if (peers > 0)
                        log_debug("  %s: accumulator not merged with %d loop(s) "
                                  "having the same next state -- the reset net, "
                                  "its polarity, the reset value or the power-up "
                                  "value differs\n",
                                  log_id(loops[0].loop.ff), peers);
                    continue;
                }
                // Keep the first and fold the rest onto it. The dead flop's Q is
                // CONNECTED to the survivor's rather than rewritten into its
                // readers: a Q that is also a module output still needs a
                // driver, and leaving the readers alone means no cell that
                // emit() later compares by RAW port has its ports moved under
                // it. The cells are removed before the connect so the dead net
                // is never briefly double-driven.
                SigSpec keep = loops[0].loop.ff->getPort(ID::Q);
                for (int i = 1; i < GetSize(loops); i++) {
                    SigSpec dead = loops[i].loop.ff->getPort(ID::Q);
                    log_debug("  %s: accumulator merged into %s -- same clock, "
                              "enable, reset, reset value and next state\n",
                              log_id(loops[i].loop.ff), log_id(loops[0].loop.ff));
                    module->remove(loops[i].loop.alu_addend);
                    module->remove(loops[i].loop.ff);
                    module->connect(dead, keep);
                    removed++;
                    again = true;
                }
            }
        }
        return removed;
    }

    // ---- A coefficient wreduce split into a shift --------------------------
    //
    // wreduce rewrites `x * c`, for a constant c with k low zero bits, as
    // `(x * (c >> k)) << k`: the constant and the product both narrow by k, and
    // the consumer reads the product k bits up with k constant zeros beneath
    // it. Same value, and fabric logic does not care.
    //
    // The `add` match does care. It tolerates sign padding ABOVE the product --
    // the other thing wreduce does -- and nothing below it, because the DSP
    // multiplies into the low bits of the ALU input and has no shifter. So the
    // adder is never even offered: the index tests the operand's bit 0, which is
    // now a constant zero, and no candidate is built. Nothing is refused, so
    // nothing is logged.
    //
    // Which product it hits matters. Yosys builds a sum left-associatively, so
    // the outermost adder can only ever be absorbed by the LAST term's DSP --
    // every earlier adder has a nearer product to go to. A power of two in the
    // last coefficient therefore costs that adder AND the output register the
    // same DSP would have held in P, and no other DSP can pick either up.
    //
    // dsp_filter_matrix's direct-form FIR is
    // `fd_y_r <= z0*C0 + z1*C1 + z2*C2 + z3*C3`. FD_C3 is -9876, divisible by
    // four; the other three are odd and fused. That one coefficient cost 34
    // adder_carry and 36 sdffre, measured on the shape in isolation
    // (tests/qlf_k6n10f/dspv4_mult_add_evencoef). Making FD_C3 odd fused all
    // three adders and the register, which is what identified this.
    //
    // The fix is to undo the split rather than to teach the pattern about it:
    // fold 2^k back into the constant and widen the product by k bits at the
    // bottom, which is the multiply the RTL wrote to begin with. Relaxing the
    // index instead would mean indexing on some bit other than 0, which changes
    // how every existing shape enumerates.
    //
    // Worth doing only where an adder is waiting for it. The shift is free in
    // fabric, so widening the constant for a multiply that is then left soft
    // costs area for nothing -- hence the sole-reader-is-an-adder requirement
    // and the port capacity check.
    int refold_shifted_coefficients(RTLIL::Module *module)
    {
        int refolded = 0;
        SigMap sm(module);

        // Driver plus readers, with a module output counted as a reader -- the
        // same convention merge_accumulators uses, and for the same reason: the
        // product's net stops being driven below, so every reader of it has to
        // be one this rewrite can see and rewrite.
        dict<SigBit, int> users;
        dict<SigBit, std::pair<RTLIL::Cell *, IdString>> reader;
        for (auto cell : module->cells())
            for (auto &conn : cell->connections()) {
                for (auto bit : sm(conn.second))
                    users[bit]++;
                if (!cell->output(conn.first))
                    for (auto bit : sm(conn.second))
                        reader[bit] = std::make_pair(cell, conn.first);
            }
        for (auto wire : module->wires())
            if (wire->port_output)
                for (auto bit : sm(wire))
                    users[bit]++;

        // Collected first: the loop below retypes ports and adds wires, and
        // iterating the cell list while doing that is asking for trouble.
        std::vector<RTLIL::Cell *> muls;
        for (auto cell : module->cells())
            if (cell->type == ID($mul))
                muls.push_back(cell);

        for (auto multiply : muls) {
            SigSpec yraw = multiply->getPort(ID::Y);
            SigSpec y = sm(yraw);
            int n = GetSize(y);
            if (n == 0)
                continue;

            int worst = 0;
            for (auto bit : y)
                if (users.count(bit))
                    worst = std::max(worst, users.at(bit));
            if (worst > 2)
                continue;
            auto rd = reader.find(y[0]);
            if (rd == reader.end())
                continue;
            RTLIL::Cell *alu_addend = rd->second.first;
            IdString port = rd->second.second;
            if (!alu_addend->type.in(ID($add), ID($sub)))
                continue;

            // Where the product sits inside the operand, and what is under it.
            // Searched rather than derived from the operand's leading zeros: a
            // product whose own low bits happen to be constant would make that
            // count overshoot.
            SigSpec op = alu_addend->getPort(port);
            SigSpec opm = sm(op);
            int k = -1;
            for (int i = 0; i + n <= GetSize(opm); i++)
                if (opm.extract(i, n) == y) {
                    k = i;
                    break;
                }
            if (k <= 0)
                continue; // k == 0 is what the pattern already takes
            if (!opm.extract(0, k).is_fully_zero())
                continue;

            // Above the product the operand must be the padding the pattern and
            // emit() already tolerate, so that rebuilding it from the wider
            // product's own sign bit is the same value.
            bool sgn = multiply->getParam(ID::A_SIGNED).as_bool() && multiply->getParam(ID::B_SIGNED).as_bool();
            SigBit pad = sgn ? y[n - 1] : SigBit(State::S0);
            bool padded = true;
            for (int i = k + n; i < GetSize(opm); i++)
                if (opm[i] != pad)
                    padded = false;
            if (!padded)
                continue;

            // Only a constant can take the shift back. A shifted product of two
            // variables is genuinely beyond the cell, and saying so is the point
            // of IN-7 -- this is the shape whose silence cost the FIR its adder.
            IdString cp;
            if (sm(multiply->getPort(ID::B)).is_fully_const())
                cp = ID::B;
            else if (sm(multiply->getPort(ID::A)).is_fully_const())
                cp = ID::A;
            else {
                log_debug("  %s: adder %s reads the product shifted up %d bit(s) "
                          "and neither operand is constant, so the shift cannot "
                          "be folded into one -- the DSP has no shifter and the "
                          "adder stays in fabric\n",
                          log_id(multiply), log_id(alu_addend), k);
                continue;
            }
            SigSpec c = sm(multiply->getPort(cp));
            if (!c.is_fully_def())
                continue;

            // c * 2^k, which is k zero bits under c's own bits.
            SigSpec c2(RTLIL::Const(State::S0, k));
            c2.append(c);

            // The widened constant still has to fit a port, or this turns a
            // multiply that at least reached a DSP into a soft one. Same test as
            // emit()'s, on the same raw port widths: the multiplier is signed, so
            // an unsigned operand needs a spare bit.
            IdString op_port = cp == ID::A ? ID::B : ID::A;
            int wc = GetSize(c2), wo = GetSize(multiply->getPort(op_port));
            bool c_signed = multiply->getParam(cp == ID::A ? ID::A_SIGNED : ID::B_SIGNED).as_bool();
            bool o_signed = multiply->getParam(op_port == ID::A ? ID::A_SIGNED : ID::B_SIGNED).as_bool();
            auto fits = [](int w, bool s, int p) { return w <= (s ? p : p - 1); };
            if (!((fits(wc, c_signed, DSPV4_A_WIDTH) && fits(wo, o_signed, DSPV4_B_WIDTH)) ||
                  (fits(wc, c_signed, DSPV4_B_WIDTH) && fits(wo, o_signed, DSPV4_A_WIDTH)))) {
                log_debug("  %s: coefficient not widened by %d bit(s) -- %dx%d "
                          "would no longer fit the %dx%d ports, and the multiply "
                          "is better off soft-shifted than soft entirely\n",
                          log_id(multiply), k, wo, wc, DSPV4_A_WIDTH, DSPV4_B_WIDTH);
                continue;
            }

            SigSpec ynew = module->addWire(NEW_ID, n + k);
            multiply->setPort(cp, c2);
            multiply->setParam(cp == ID::A ? ID::A_WIDTH : ID::B_WIDTH, GetSize(c2));
            multiply->setPort(ID::Y, ynew);
            multiply->setParam(ID::Y_WIDTH, n + k);

            // The operand's low k zeros and the product become the wider
            // product; the padding above is rebuilt from its sign bit, which is
            // the same bit the narrow product's was.
            SigSpec fixed = ynew;
            SigBit npad = sgn ? ynew[n + k - 1] : SigBit(State::S0);
            while (GetSize(fixed) < GetSize(op))
                fixed.append(npad);
            alu_addend->setPort(port, fixed);

            // The narrow product's net is CONNECTED to the wide one's high bits
            // rather than left undriven. wreduce fills the bits it dropped with
            // module-level connections off the product's own top bit, and those
            // do not appear in the cell-port tally above -- so the tally can
            // call the product sole-read while a connection still refers to it.
            // Same reasoning as the merged accumulator's Q.
            module->connect(yraw, ynew.extract(k, n));

            log_debug("  %s: coefficient widened to %d bits so the product lands "
                      "in the low bits of %s -- wreduce had split out a factor of "
                      "2^%d\n",
                      log_id(multiply), GetSize(c2), log_id(alu_addend), k);
            refolded++;
        }
        return refolded;
    }

    // ---- Phase 3: operand register absorption (T3.1 / T3.2) -------------
    //
    // A chain of design flops walked back from a multiply operand, plus the
    // control signals every flop in it agreed on.
    // A flop's synchronous reset and whether it is active high. A flop with no
    // reset gives constant 1, active low: never asserted, like a tied-off RSTN.
    struct FlopReset {
        SigSpec signal = SigSpec(State::S1);
        bool active_high = false;
    };
    static FlopReset flop_reset(RTLIL::Cell *ff)
    {
        FlopReset reset;
        if (ff != nullptr && ff->hasPort(ID(SRST))) {
            reset.signal = ff->getPort(ID(SRST));
            reset.active_high = ff->getParam(ID(SRST_POLARITY)).as_bool();
        }
        return reset;
    }

    struct FlopChain {
        // What the walk found, for emit() to record when this walk is the real
        // one: why a stage stayed in fabric, notes for the walk summary, pre-
        // adders left in fabric behind a register no AD bank holds, and how
        // many walks ended with no register or with every stage taken.
        std::vector<std::string> stall_reasons;
        std::vector<std::string> walk_notes;
        std::vector<std::pair<RTLIL::Cell *, std::string>> preadders_left;
        int ended_empty = 0;
        int ended_full = 0;
        // One entry per REGISTER STAGE, nearest the operand first. A stage is a
        // set of flops rather than a single one: a 32-bit operand is routinely
        // driven by several narrower registers side by side, and the DSP's bank
        // takes the whole width, so all the flops covering one stage are
        // absorbed together into that bank.
        //
        // stage_flops[i] holds the flops forming stage i; stage_d[i] is the value
        // feeding it, assembled bit-by-bit from those flops' D ports in the
        // operand's own bit order. Keeping the assembled D per stage is what lets
        // the caller wire the port from an arbitrary mix of registers.
        std::vector<std::vector<RTLIL::Cell *>> stage_flops;
        std::vector<SigSpec> stage_d;
        // Set once any stage in this chain has a reader besides this operand.
        // It applies to the WHOLE chain, not just that stage: if stage 0 is
        // copied into several DSPs, every one of those copies needs stage 1 as
        // well, so stage 1 has to be copied too even though its own only reader
        // is stage 0. Getting this wrong let the first DSP move the deeper flop
        // out from under the others, which then stalled on
        // "already absorbed by another DSP" and absorbed one stage instead of
        // two -- shared_input_1reg_wrap took 12 A1 banks down to 2.
        bool copy_dsp_reg = false;
        SigSpec source; // D of the last stage -- the port value
        SigSpec clk;
        // Enable and async reset are kept as the RAW signal plus its polarity,
        // and only inverted when the cell is wired. Inverting inside the walk
        // created one $not per chain and then compared the two inverters'
        // OUTPUT nets, which are never equal -- so an active-high reset silently
        // absorbed nothing while an active-low one absorbed fine.
        SigSpec en = SigSpec(State::S1), arst = SigSpec(State::S1);
        bool en_inv = false, arst_inv = false;
        // CLK is shared by every leaf, so it is pinned as soon as anything is
        // absorbed -- including by the output flop, which seeds it.
        //
        // The RESET is shared with the M bank, which seeds it, but not with the
        // P bank: P resets on ACCRSTN alone (ffb dsp4_top.v:399-414 since
        // 6f731b2, and the arch's lr_ff_acc in both modes). Until 2026-10-21 the
        // output flop seeded the reset too, on the belief that the silicon ANDs
        // RSTN into P's reset; that kept operand chains on another reset out of
        // the cell for nothing.
        //
        // The ENABLE is genuinely per-port: CEA, CEB and CEP are separate and
        // nothing ANDs them, so it is pinned only once a flop joins this chain.
        bool have_clk = false;
        bool have_rst = false;
        bool have_en = false;
    };

    // The controls a chain must agree with before its first stage: the clock,
    // and -- only when an M register is absorbed -- the reset. S1 means none.
    struct Seed {
        SigSpec clk;
        SigSpec rst = SigSpec(State::S1);
        bool rst_inv = false;
        bool has_clk = false;
        bool has_rst = false;
    };

    // Resolve a chain's control to a wire, inverting once if the source was the
    // opposite polarity from what the leaf wants. One inverter per signal: asking
    // again for the same signal returns the first inverter's output, so four
    // registers held by one `if (!stall)` reach their four CE pins through one
    // net, not four. Anything that counts nets, ql_dsp4_check and the DSP-V4
    // techmap's clock-enable limit among them, then sees one enable.
    SigSpec resolve(RTLIL::Module *module, const SigSpec &sig, bool invert)
    {
        if (!invert)
            return sig;
        SigSpec signal = sigmapper(sig);
        auto found = inverted.find(signal);
        if (found != inverted.end())
            return found->second;
        return inverted[signal] = module->Not(NEW_ID, sig);
    }

    // Two SigSpecs describe the same value.
    static bool same(const SigSpec &a, const SigSpec &b) { return a == b; }

    // Can this flop's controls join a chain that already has these controls?
    // dsp4_logical_map.v gives every internal register one shared CLK, one
    // enable per port (CEA feeds both A stages), and RSTN for the operand banks
    // with ACCRSTN for the accumulator. So the clock must agree with everything
    // absorbed into the cell, while the enable and reset only have to agree
    // with the rest of THIS chain.
    static bool controls_agree(FlopChain &c, const SigSpec &clk, const SigSpec &en, bool en_inv, const SigSpec &arst, bool arst_inv)
    {
        if (c.have_clk && !same(c.clk, clk))
            return false;
        if (c.have_rst && !(same(c.arst, arst) && c.arst_inv == arst_inv))
            return false;
        if (c.have_en && !(same(c.en, en) && c.en_inv == en_inv))
            return false;
        return true;
    }

    // T3.1 -- collect absorbable flops behind `sig`, nearest first.
    //
    // A flop qualifies only if: it drives exactly this value and nothing else
    // (otherwise absorbing would steal a value another cell reads), it is a
    // rising-edge flop, and any async reset is to zero -- the leaf resets to
    // zero and cannot express anything else.
    // `port` names the operand being walked (A / B / C) so the diagnostics below
    // can say which one stalled. Absorption failures used to be entirely silent:
    // the walk just stopped, and the only visible effect was extra flops in
    // fabric -- the same class of invisible QoR loss IN-7 exists to prevent.
    // What every operand chain must agree with before its first stage. CLK is
    // shared by every bank, so the clock comes from the register that already
    // pins it: M, else the result register. RSTN is shared with M but not with
    // the result register -- the P bank resets on ACCRSTN alone (ffb
    // dsp4_top.v:399-414, and the arch's lr_ff_acc) -- so only M seeds the reset.
    static Seed cell_seed(RTLIL::Cell *mff, RTLIL::Cell *ff)
    {
        Seed seed;
        RTLIL::Cell *clk_from = mff != nullptr ? mff : ff;
        if (clk_from != nullptr) {
            seed.clk = clk_from->getPort(ID(CLK));
            seed.has_clk = true;
        }
        if (mff != nullptr) {
            seed.has_rst = true;
            FlopReset m_reset = flop_reset(mff);
            seed.rst = m_reset.signal;
            seed.rst_inv = m_reset.active_high;
        }
        return seed;
    }

    // Records what a real walk found. A walk run only to compare two operand
    // orders is not recorded: it decided nothing.
    void record_walk(const FlopChain &chain)
    {
        left_in_fabric.insert(left_in_fabric.end(), chain.stall_reasons.begin(), chain.stall_reasons.end());
        walk_counts.insert(walk_counts.end(), chain.walk_notes.begin(), chain.walk_notes.end());
        for (auto &left : chain.preadders_left)
            refuse(left.first, left.second);
        walk_end_none += chain.ended_empty;
        walk_end_exhausted += chain.ended_full;
    }

    FlopChain collect_flops(RTLIL::Module *, SigSpec sig, int max_depth, const Seed &seed, const char *port, RTLIL::Cell *mul)
    {
#define STALL(key, reason, ...)                                                                                                                      \
    do {                                                                                                                                             \
        chain.stall_reasons.push_back(key);                                                                                                          \
        log_debug("  %s: %s operand register not absorbed after %d stage(s)"                                                                         \
                  " -- " reason "\n",                                                                                                                \
                  log_id(mul), port, GetSize(chain.stage_flops), ##__VA_ARGS__);                                                                     \
    } while (0)
        // The walk has to stop somewhere, and stopping is not a refusal: an
        // operand that never had a register, or one whose every stage is already
        // taken, is a *finished* walk. Counting those as stalls buried the
        // refusals worth acting on -- on the dsp suite they outnumbered them 664
        // to 10, and the ranked summary opened with the one line that meant
        // nothing.
#define WALK_END(reason, ...)                                                                                                                        \
    do {                                                                                                                                             \
        if (GetSize(chain.stage_flops) == 0)                                                                                                         \
            chain.ended_empty++;                                                                                                                     \
        else                                                                                                                                         \
            chain.ended_full++;                                                                                                                      \
        log_debug("  %s: %s operand register walk ended after %d stage(s)"                                                                           \
                  " -- " reason "\n",                                                                                                                \
                  log_id(mul), port, GetSize(chain.stage_flops), ##__VA_ARGS__);                                                                     \
    } while (0)
        FlopChain chain;
        chain.source = sig;
        // A cross-path cell leaves one multiplier port empty. With no bits,
        // every bit "resolves to a flop" and the walk would count empty stages.
        if (sig.empty())
            return chain;
        // Seeding pins what this cell has already fixed: the clock, and the
        // reset when M is absorbed -- see FlopChain. The enable is left free:
        // CEP does not constrain CEA/CEB.
        if (seed.has_clk) {
            chain.clk = seed.clk;
            chain.have_clk = true;
        }
        if (seed.has_rst) {
            chain.arst = seed.rst;
            chain.arst_inv = seed.rst_inv;
            chain.have_rst = true;
        }
        while (GetSize(chain.stage_flops) < max_depth) {
            SigSpec src = sigmapper(chain.source);

            // Resolve every bit of the operand to its driving flop. All of them
            // must resolve: absorbing only part of a stage would leave the rest
            // in fabric one cycle behind, which is a wrong answer rather than a
            // missed optimisation.
            std::vector<std::pair<RTLIL::Cell *, int>> per_bit;
            per_bit.reserve(GetSize(src));
            bool all_flops = true;
            for (auto bit : src) {
                auto it = flop_bit.find(bit);
                if (it == flop_bit.end()) {
                    all_flops = false;
                    break;
                }
                per_bit.push_back(it->second);
            }
            if (!all_flops) {
                // Classify for the log: an async-reset driver can never be
                // absorbed (the DSP has no routable async reset), while a
                // combinational driver simply is not a register.
                int nff = 0, nasync = 0, ncomb = 0;
                for (auto bit : src) {
                    auto d = bit_driver.find(bit);
                    if (d == bit_driver.end()) {
                        ncomb++;
                        continue;
                    }
                    RTLIL::Cell *dc = d->second;
                    if (dc->type.in(ID($adff), ID($adffe), ID($adffsr), ID($aldff), ID($aldffe))) {
                        nasync++;
                        // An async flop holding an add or subtract is a pre-adder
                        // the pattern never offered; name it, as for an enable.
                        auto drv = bit_driver.find(sigmapper(dc->getPort(ID::D))[0]);
                        if (drv != bit_driver.end() && drv->second->type.in(ID($add), ID($sub)))
                            chain.preadders_left.push_back(
                              {drv->second, "pre-adder: its output register has an async reset, which no bank can hold"});
                    } else if (dc->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe), ID($sdffce)))
                        nff++;
                    else
                        ncomb++;
                }
                if (nasync > 0 && nff == 0)
                    STALL("driver is an async-reset flop (no routable async reset on the DSP)", "driver is an async-reset flop");
                else if (nff == 0)
                    WALK_END("operand is combinational here, no register stage to take"
                             " (%d comb bit(s))",
                             ncomb);
                else
                    STALL("operand is only partly register-driven",
                          "operand is only partly register-driven -- absorbing part of a"
                          " stage would leave the rest a cycle behind"
                          " (%d ff / %d async / %d comb bits)",
                          nff, nasync, ncomb);
                break;
            }

            // The distinct flops forming this stage, and how many of the
            // operand's bits each contributes.
            std::vector<RTLIL::Cell *> stage;
            dict<RTLIL::Cell *, int> bits_used;
            for (auto &pb : per_bit) {
                if (!bits_used.count(pb.first))
                    stage.push_back(pb.first);
                bits_used[pb.first]++;
            }

            bool ok = true;
            for (auto ff : stage) {
                SigSpec q = ff->getPort(ID::Q);
                bool operand_uses_only_part_of_flop = bits_used.at(ff) != GetSize(q);
                if (operand_uses_only_part_of_flop) {
                    log_debug("  %s: flop %s gives %d of its %d bits to this "
                              "operand, so it is copied, not moved\n",
                              port, log_id(ff), bits_used.at(ff), GetSize(q));
                    chain.copy_dsp_reg = true;
                }
                // A flop with several readers is COPIED rather than moved: the
                // bank is wired from the flop's D, so it recomputes the same
                // value on the same edge, and the fabric flop is left standing
                // for its other readers. Once every reader has taken a copy the
                // original is userless and gets dropped at the end of the run.
                //
                // This is what Synplify does, and it is free: the bank exists
                // inside the DSP tile whether or not it is used, so a shared
                // operand register costs one bank per reader and no fabric flop
                // at all. shared_input_1reg_wrap is 12 A2 banks over 6 registers
                // with nothing left outside; refusing instead left 108 flops in
                // fabric. Not a cascade -- Synplify uses no ACIN/BCIN anywhere.
                //
                // A flop already MOVED by an earlier DSP is a different matter:
                // that one is queued for removal, so a second claim on it would
                // be reading a value that is about to disappear. Only shared
                // flops can be claimed twice.
                if (absorbed.count(ff) && !shared_claimed.count(ff)) {
                    STALL("driving flop already absorbed by another DSP", "already absorbed by another DSP");
                    ok = false;
                    break;
                }
                if (sig_users(q) > 2 || shared_claimed.count(ff) || operand_uses_only_part_of_flop)
                    chain.copy_dsp_reg = true;
                if (!ff->getParam(ID(CLK_POLARITY)).as_bool()) {
                    STALL("falling-edge flop (banks are rising-edge)", "falling-edge flop");
                    ok = false;
                    break;
                }
                if (dspv4_flop_attrs_block(ff)) {
                    STALL("flop carries keep or a non-zero init", "keep or non-zero init");
                    ok = false;
                    break;
                }
                if (ff->hasPort(ID(SRST)) && !ff->getParam(ID(SRST_VALUE)).is_fully_zero()) {
                    STALL("flop resets to a non-zero value", "resets to non-zero; bank resets to 0");
                    ok = false;
                    break;
                }
            }
            if (!ok)
                break;

            // Every flop in the stage shares one bank, so they must agree with
            // each other AND with whatever this cell already absorbed.
            SigSpec s_clk, s_en(State::S1), s_arst(State::S1);
            bool s_en_inv = false, s_arst_inv = false, first = true, agree = true;
            for (auto ff : stage) {
                SigSpec en(State::S1), arst(State::S1);
                bool en_inv = false, arst_inv = false;
                if (ff->hasPort(ID(EN))) {
                    en = ff->getPort(ID(EN));
                    en_inv = !ff->getParam(ID(EN_POLARITY)).as_bool();
                }
                FlopReset reset = flop_reset(ff);
                arst = reset.signal;
                arst_inv = reset.active_high;
                SigSpec clk = ff->getPort(ID(CLK));
                if (first) {
                    s_clk = clk;
                    s_en = en;
                    s_en_inv = en_inv;
                    s_arst = arst;
                    s_arst_inv = arst_inv;
                    first = false;
                } else if (!same(s_clk, clk) || !same(s_en, en) || s_en_inv != en_inv || !same(s_arst, arst) || s_arst_inv != arst_inv) {
                    STALL("flops in one stage disagree on clock/reset/enable", "flops forming this stage disagree on clock/reset/enable");
                    agree = false;
                    break;
                }
            }
            if (!agree)
                break;
            if (!controls_agree(chain, s_clk, s_en, s_en_inv, s_arst, s_arst_inv)) {
                STALL("clock/reset/enable disagree with the rest of the cell", "control signals disagree with what the cell already absorbed");
                break;
            }

            // Assemble the stage's D in the operand's own bit order, so the port
            // can be driven from an arbitrary mix of registers.
            SigSpec d;
            for (auto &pb : per_bit)
                d.append(pb.first->getPort(ID::D)[pb.second]);

            chain.clk = s_clk;
            chain.en = s_en;
            chain.en_inv = s_en_inv;
            chain.arst = s_arst;
            chain.arst_inv = s_arst_inv;
            chain.have_clk = true;
            chain.have_rst = true;
            chain.have_en = true;
            chain.stage_flops.push_back(stage);
            chain.stage_d.push_back(d);
            chain.source = d;

            // An enabled flop holding an add or subtract is a pre-adder we
            // could not fold. The AD bank has no enable (ffb preadd_path.v
            // ties E to 1), so the pattern only matches $dff and $sdff and
            // this shape never reaches the AD refusals in emit(). Name the
            // pre-adder, or it sits in fabric with no line in the summary.
            for (auto ff : stage) {
                if (ff->type.in(ID($dff), ID($sdff)))
                    continue;
                auto drv = bit_driver.find(sigmapper(ff->getPort(ID::D))[0]);
                if (drv != bit_driver.end() && drv->second->type.in(ID($add), ID($sub)))
                    chain.preadders_left.push_back(
                      {drv->second, "pre-adder: its output register has a clock enable, which the AD bank does not have"});
            }
        }
        // Only a stall if another full stage was waiting behind the last one.
        // Filling the bank with nothing left in fabric is a complete
        // absorption, and D's limit of 1 makes that the common case.
        if (GetSize(chain.stage_flops) == max_depth) {
            bool stage_left_behind = true;
            for (auto bit : sigmapper(chain.source))
                if (!flop_bit.count(bit)) {
                    stage_left_behind = false;
                    break;
                }
            if (stage_left_behind)
                chain.walk_notes.push_back("reached the bank depth limit");
        }
#undef STALL
#undef WALK_END
        return chain;
    }

    // Readers of a signal, from the per-module tally built in index_module().
    // Counted the same way the pmgen `nusers` guards are, so "2" means driven
    // here and read in exactly one place.
    int sig_users(const SigSpec &sig)
    {
        int worst = 0;
        for (auto bit : sigmapper(sig)) {
            auto it = bit_users.find(bit);
            if (it != bit_users.end())
                worst = std::max(worst, it->second);
        }
        return worst;
    }

    // The register reading `sig`, or nullptr. Read off the D-port index so the
    // diagnostics do not have to walk the module.
    RTLIL::Cell *register_on(const SigSpec &sig)
    {
        if (GetSize(sig) == 0)
            return nullptr;
        auto it = register_on_bit.find(sigmapper(sig)[0]);
        if (it == register_on_bit.end() || absorbed.count(it->second))
            return nullptr;
        return it->second;
    }

    // Why the P bank cannot hold the register on `result`. Each branch mirrors
    // one guard in the pattern, which drops a candidate without a word.
    // The reason a result register gets when nothing about the register itself
    // kept it out.
    static constexpr const char *NOT_OFFERED = "the pattern did not offer it";

    std::string why_not_in_p(RTLIL::Cell *reg, const SigSpec &result)
    {
        if (!reg->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe)))
            return stringf("%s has no DSP equivalent", log_id(reg->type));
        if (!reg->getParam(ID(CLK_POLARITY)).as_bool())
            return "it is clocked on the falling edge";
        if (dspv4_flop_attrs_block(reg))
            return "it carries keep or a non-zero init";
        // Not a pattern guard but emit()'s, which refuses the offer.
        if (reg->hasPort(ID(SRST)) && !reg->getParam(ID(SRST_VALUE)).is_fully_zero())
            return "it resets to a non-zero value, and the P bank resets to zero";
        SigSpec res = sigmapper(result);
        pool<SigBit> res_bits;
        for (auto bit : res)
            res_bits.insert(bit);

        // The pattern's fan-out guard, asked exactly: it counts a module port as
        // a reader, and a sign bit repeated inside D as one reader rather than
        // two. sig_users() answers neither question.
        RTLIL::Module *module = reg->module;
        for (auto wire : module->wires())
            if (wire->port_output)
                for (auto bit : sigmapper(wire))
                    if (res_bits.count(bit))
                        return "the unregistered result is a module output";
        for (auto other : module->cells())
            if (other != reg)
                for (auto &conn : other->connections())
                    if (!other->output(conn.first))
                        for (auto bit : sigmapper(conn.second))
                            if (res_bits.count(bit))
                                return "the unregistered result has another reader";

        SigSpec d = sigmapper(reg->getPort(ID::D));
        if (GetSize(d) < GetSize(res) || d.extract(0, GetSize(res)) != res)
            return "it registers the result mixed with other data";
        return NOT_OFFERED;
    }

    // Index a module once: which flop drives which value, and how many places
    // read each bit. Rebuilding either per candidate made the pass quadratic.
    void index_module(RTLIL::Module *module)
    {
        flop_bit.clear();
        register_on_bit.clear();
        refused_output_reg.clear();
        ad_reg_taken.clear();
        ad_rival.clear();
        refused_cell.clear();
        bit_users.clear();
        bit_driver.clear();
        absorbed.clear();
        shared_claimed.clear();
        inverted.clear();
        sigmapper.set(module);
        for (auto cell : module->cells()) {
            if (cell->hasPort(ID::D) && cell->hasPort(ID::Q))
                for (auto bit : sigmapper(cell->getPort(ID::D)))
                    register_on_bit[bit] = cell;
            for (auto &conn : cell->connections()) {
                for (auto bit : sigmapper(conn.second))
                    bit_users[bit]++;
                if (cell->output(conn.first))
                    for (auto bit : sigmapper(conn.second))
                        bit_driver[bit] = cell;
            }
            // Absorbable flop shapes. The DSP's only fabric-reachable reset is
            // SYNCHRONOUS -- the operating mode drives each leaf R from rstn_i
            // (ACC from accrstn_i) off the routable IC0 bus, and the async pin
            // is chip-global with Fc = 0 and not exposed at all. So an $adff
            // cannot be expressed and stays in fabric.
            //
            // $sdffce is excluded on purpose: there the enable gates the reset,
            // while the DSP flop (and $sdffe) resets regardless of the enable.
            // Absorbing one would hold a register that should have cleared.
            if (cell->type.in(ID($dff), ID($dffe), ID($sdff), ID($sdffe))) {
                SigSpec q = cell->getPort(ID::Q);
                for (int i = 0; i < GetSize(q); i++)
                    flop_bit[sigmapper(q[i])] = std::make_pair(cell, i);
            }
        }
        // A module output reads the bit too, exactly as pmgen's nusers counts
        // it. A register whose only other reader is a port has to be copied
        // into the bank, not moved -- moving it left the port undriven.
        for (auto wire : module->wires())
            if (wire->port_output)
                for (auto bit : sigmapper(wire))
                    bit_users[bit]++;
    }

    // ---- A per-stage addend k beside a link (MULT_ADD_C_CASC) ----
    // Kept below emit() and the other NEW_ID sites: those cell names carry
    // their source line, and the netlist at -chain_max 0 must not change.

    // A $add input that reads an emitted cell's P from bit 0.
    struct LinkInput {
        RTLIL::Cell *source;
        bool on_a;
        AlignedRead read;
    };

    // The inputs of `add` that read an emitted cell's P from bit 0, sign- or
    // zero-extended, in name order of that cell.
    static std::vector<LinkInput> link_inputs(SigMap &sigmap, RTLIL::Cell *add, const dict<SigBit, RTLIL::Cell *> &driver_of_bit_0)
    {
        std::vector<LinkInput> inputs;
        for (bool on_a : {true, false}) {
            SigSpec in = sigmap(add->getPort(on_a ? ID::A : ID::B));
            auto driver = driver_of_bit_0.find(in[0]);
            if (driver == driver_of_bit_0.end())
                continue;
            AlignedRead read = aligned_read(in, sigmap(driver->second->getPort(ID(P))));
            if (read.extension != Extension::OTHER)
                inputs.push_back({driver->second, on_a, read});
        }
        if (GetSize(inputs) == 2 && name_sorts_first(inputs[1].source, inputs[0].source))
            std::swap(inputs[0], inputs[1]);
        return inputs;
    }

    static bool reads_signed(RTLIL::Cell *add, bool on_a) { return add->getParam(on_a ? ID::A_SIGNED : ID::B_SIGNED).as_bool(); }

    // Grouping 2, a*b + (prev + k): the consumer's C is t, a fabric $add's sum,
    // and one $add input is prev, another cell's P. The link carries prev and k
    // moves to C. C must read all of t, and the $add all of prev, from bit 0.
    void find_grouping_2(RTLIL::Module *module, SigMap &sigmap, const ModuleNets &nets, RTLIL::Cell *consumer, RTLIL::Cell *add, const SigSpec &c,
                         const dict<SigBit, RTLIL::Cell *> &driver_of_bit_0, std::vector<CascadeLink> &links, pool<RTLIL::Cell *> &claimed_adders)
    {
        SigSpec t = sigmap(add->getPort(ID::Y));
        AlignedRead t_read = aligned_read(c, t);
        if (t_read.bits < GetSize(t) || t_read.extension == Extension::OTHER)
            return;
        std::vector<LinkInput> inputs = link_inputs(sigmap, add, driver_of_bit_0);
        if (inputs.empty())
            return;
        // Of two, the first in name order that the $add reads signed and sign-extended.
        const LinkInput *in_p = &inputs[0];
        for (auto &input : inputs)
            if (input.read.extension == Extension::SIGN && reads_signed(add, input.on_a)) {
                in_p = &input;
                break;
            }

        CascadeLink link;
        link.source = in_p->source;
        link.consumer = consumer;
        link.sum_bits = in_p->read.bits;
        link.consumer_mode = mode_name_of.at(consumer);
        if (t_read.extension == Extension::ZERO || in_p->read.extension == Extension::ZERO) {
            refuse_in_finder(link, CASCADE_READ_UNSIGNED);
            return;
        }
        if (!reads_signed(add, in_p->on_a)) {
            refuse_in_finder(link, ADDEND_READ_UNSIGNED);
            return;
        }
        std::vector<Reader> t_readers = nets.readers_of(sigmap, add, ID::Y);
        if (GetSize(t_readers) != 1) {
            refuse_in_finder(link, ADDEND_OTHER_READER);
            return;
        }
        if (add->get_bool_attribute(ID::keep) || nets.net_is_kept(sigmap, t)) {
            refuse_in_finder(link, ADDEND_KEPT);
            return;
        }
        link.grouping = 2;
        link.addend_adder = add;
        link.removed_bits = GetSize(t);
        link.addend_bits = signed_width(sigmap(add->getPort(in_p->on_a ? ID::B : ID::A)));
        if (verbose) {
            log("  cascade candidate: %s.%s -> %s (%d-bit sum, addend grouping 2)\n", log_id(module), log_id(link.source), log_id(consumer),
                link.sum_bits);
            if (GetSize(inputs) == 2)
                log("  cascade: %s: %s's P is the link, the other input is the addend\n", log_id(add), log_id(link.source));
        }
        links.push_back(link);
        claimed_adders.insert(add);
    }

    // A plain link whose consumer's P one $add reads: grouping 1's candidate.
    struct Grouping1Try {
        CascadeLink *link;
        RTLIL::IdString port;
        int p_readers;
    };

    // Grouping 1, (a*b + prev) + k: a fabric $add reads a plain link's
    // consumer's P. Folding it puts k on the consumer's C, and the consumer's P
    // drives the $add's sum. A failed check declines the fold and keeps the
    // plain link. Each consumer on one $add is tried, in name order, and the
    // first that passes takes it.
    void find_grouping_1(SigMap &sigmap, const ModuleNets &nets, std::vector<CascadeLink> &links, const pool<RTLIL::Cell *> &claimed_adders)
    {
        std::vector<RTLIL::Cell *> adders;
        dict<RTLIL::Cell *, std::vector<Grouping1Try>> tries_on;
        for (CascadeLink &link : links) {
            if (link.grouping != 0 || link.consumer_mode != ADDEND_CONSUMER_MODE)
                continue;
            std::vector<Reader> readers = nets.readers_of(sigmap, link.consumer, ID(P));
            const Reader *on_adder = nullptr;
            bool claimed = false;
            for (auto &reader : readers)
                if (reader.cell != nullptr && is_foldable_add(reader.cell) && reader.port.in(ID::A, ID::B)) {
                    claimed = claimed || claimed_adders.count(reader.cell);
                    if (on_adder == nullptr)
                        on_adder = &reader;
                }
            if (on_adder == nullptr)
                continue;
            if (claimed) {
                if (verbose)
                    log("  cascade: %s -> %s: grouping 1 skipped, its $add is grouping 2's\n", log_id(link.source), log_id(link.consumer));
                continue;
            }
            if (!tries_on.count(on_adder->cell))
                adders.push_back(on_adder->cell);
            tries_on[on_adder->cell].push_back({&link, on_adder->port, GetSize(readers)});
        }
        for (auto add : adders) {
            std::vector<Grouping1Try> &tries = tries_on.at(add);
            std::sort(tries.begin(), tries.end(),
                      [](const Grouping1Try &x, const Grouping1Try &y) { return name_sorts_first(x.link->consumer, y.link->consumer); });
            const Grouping1Try *chosen = nullptr;
            int chosen_s_bits = 0, passed = 0;
            for (auto &attempt : tries) {
                int s_bits = check_grouping_1(sigmap, nets, add, attempt);
                if (s_bits == 0)
                    continue;
                passed++;
                if (chosen == nullptr) {
                    chosen = &attempt;
                    chosen_s_bits = s_bits;
                }
            }
            if (chosen != nullptr)
                take_grouping_1(sigmap, add, *chosen, chosen_s_bits, passed);
        }
    }

    // The finder's grouping-1 checks on one try. Returns the width of s, a*b +
    // prev, as the $add reads it, or 0 when this consumer cannot take the $add.
    // A failed check is a counted decline; a read that is not all of s from
    // bit 0 is no attempt and is not counted.
    int check_grouping_1(SigMap &sigmap, const ModuleNets &nets, RTLIL::Cell *add, const Grouping1Try &attempt)
    {
        CascadeLink &link = *attempt.link;
        AlignedRead s_read = aligned_read(sigmap(add->getPort(attempt.port)), sigmap(link.consumer->getPort(ID(P))));
        if (s_read.extension != Extension::SIGN) {
            if (verbose)
                log("  cascade: %s -> %s: not grouping 1, %s does not read the whole result\n", log_id(link.source), log_id(link.consumer),
                    log_id(add));
            return 0;
        }
        const char *reason = nullptr;
        if (attempt.p_readers != 1)
            reason = ADDEND_OTHER_READER;
        else if (!reads_signed(add, attempt.port == ID::A))
            reason = ADDEND_READ_UNSIGNED;
        else if (GetSize(add->getPort(ID::Y)) > DSPV4_P_WIDTH)
            reason = ADDEND_RESULT_TOO_WIDE;
        else if (link.consumer->getParam(ID(PREG)).as_bool())
            reason = ADDEND_SUM_REGISTERED;
        else if (add->get_bool_attribute(ID::keep) || nets.p_is_kept(sigmap, link.consumer))
            reason = ADDEND_KEPT;
        if (reason != nullptr) {
            decline_grouping(link, reason);
            return 0;
        }
        return s_read.bits;
    }

    void take_grouping_1(SigMap &sigmap, RTLIL::Cell *add, const Grouping1Try &attempt, int s_bits, int passed)
    {
        CascadeLink &link = *attempt.link;
        link.grouping = 1;
        link.addend_adder = add;
        link.removed_bits = s_bits;
        link.addend_bits = signed_width(sigmap(add->getPort(attempt.port == ID::A ? ID::B : ID::A)));
        if (verbose)
            log("  cascade: %s -> %s: grouping 1, %s folds%s\n", log_id(link.source), log_id(link.consumer), log_id(add),
                passed > 1 ? ", first in name order of the cells that can take it" : "");
    }

    // A grouping-1 check failed. The link stays, as a plain link; only the $add
    // fold is declined, so it is not counted as a refusal.
    void decline_grouping(CascadeLink &link, const std::string &reason)
    {
        grouping_declined[reason]++;
        if (verbose)
            log("  cascade: %s -> %s: grouping 1 declined, %s; plain link kept\n", log_id(link.source), log_id(link.consumer), reason.c_str());
        link.grouping = 0;
        link.addend_adder = nullptr;
        link.addend_bits = 0;
        link.removed_bits = 0;
    }

    // The RTL wire an addend fold removes held its partial sum: a*b + prev in
    // grouping 1, prev + k in grouping 2. The DSP carries 50 bits there.
    bool removed_wire_holds(SigMap &sigmap, const CascadeLink &link, uint64_t source_range, bool source_is_full_port)
    {
        if (source_is_full_port)
            return link.removed_bits >= DSPV4_P_WIDTH;
        uint64_t added = link.grouping == 1 ? cell_product_bound(sigmap, link.consumer, P_RANGE_ROWS.at(link.consumer_mode).operands)
                                            : uint64_t(1) << (link.addend_bits - 1);
        return link.removed_bits >= bits_for(source_range + added);
    }

    // The addend k goes on the consumer's C and the $add goes. In grouping 1
    // the consumer's P drives what the $add's sum drove.
    void make_addend_link(RTLIL::Module *module, SigMap &sigmap, const CascadeLink &link)
    {
        RTLIL::Cell *add = link.addend_adder;
        RTLIL::Cell *dsp = link.grouping == 1 ? link.consumer : link.source;
        bool a_is_dsp = sigmap(add->getPort(ID::A))[0] == sigmap(dsp->getPort(ID(P)))[0];
        RTLIL::SigSpec k = add->getPort(a_is_dsp ? ID::B : ID::A);
        k.extend_u0(DSPV4_C_WIDTH, reads_signed(add, !a_is_dsp));
        link.consumer->setPort(ID(C), k);
        if (link.grouping == 1) {
            // The finder declined a sum wider than P.
            RTLIL::SigSpec y = add->getPort(ID::Y);
            module->connect(y, link.consumer->getPort(ID(P)).extract(0, GetSize(y)));
        }
        module->remove(add);
        change_mode(link.consumer, ADDEND_LINK_MODE);
    }

    // ---- A wide multiply's pieces joined by PCIN >> 17 (MULT_ADD_PCIN17) ----

    // Every MULT_ADD_C cell whose C operand reads another emitted cell's P
    // shifted right by 17 bits (C[n] = P[n+17], sign-extended above).
    // A plain link's consumer has changed mode by now, so it never matches.
    // A source whose PCOUT a plain link already took is in pcout_in_use.
    // `plain_chain_cells` holds the cells on each plain chain, by its head.
    std::vector<Pcin17Link> find_pcin17_links(RTLIL::Module *module, SigMap &sigmap, const dict<RTLIL::Cell *, int> &plain_chain_cells)
    {
        std::vector<RTLIL::Cell *> cells;
        for (auto cell : module->cells())
            if (emitted_this_run.count(cell))
                cells.push_back(cell);

        // Map P[17] to the cell that drives it.
        dict<SigBit, RTLIL::Cell *> driver_of_p17;
        for (auto cell : cells) {
            SigSpec p = sigmap(cell->getPort(ID(P)));
            if (GetSize(p) > 17 && p[17].wire != nullptr)
                driver_of_p17[p[17]] = cell;
        }

        std::vector<Pcin17Link> candidates;
        for (auto consumer : cells) {
            const std::string &mode = mode_name_of.at(consumer);
            if (!PCIN17_WORD.count(mode) || !consumer->hasPort(ID(C)))
                continue;
            SigSpec c = sigmap(consumer->getPort(ID(C)));
            auto it = driver_of_p17.find(c[0]);
            if (it == driver_of_p17.end())
                continue;
            RTLIL::Cell *source = it->second;
            if (source == consumer) {
                log_debug("  PCIN>>17 skipped %s.%s: source feeds its own PCIN\n", log_id(module), log_id(source));
                continue;
            }
            if (source->hasPort(ID(PCIN)) && sigmap(source->getPort(ID(PCIN)))[0].wire != nullptr) {
                log_debug("  PCIN>>17 skipped %s.%s -> %s: source already reads PCIN\n", log_id(module), log_id(source), log_id(consumer));
                continue;
            }
            if (pcout_in_use.count(source)) {
                log_debug("  PCIN>>17 skipped %s.%s -> %s: PCOUT already claimed\n", log_id(module), log_id(source), log_id(consumer));
                continue;
            }
            if (consumer->getParam(ID(CREG)).as_int() != 0) {
                if (verbose)
                    log("  PCIN>>17 refused %s.%s -> %s: %s\n", log_id(module), log_id(source), log_id(consumer), CASCADE_REGISTERED);
                continue;
            }
            SigSpec p = sigmap(source->getPort(ID(P)));
            AlignedRead read = aligned_read(c, p.extract(17, GetSize(p) - 17));
            // A zero-extended read stays refused at any width, so it is named before the width.
            if (read.extension == Extension::ZERO) {
                log_pcin17_refused(module, source, consumer, CASCADE_PCIN17_READ_UNSIGNED);
                continue;
            }
            int shifted_range = pcin17_shifted_range(sigmap, source);
            if (shifted_range > 0 && read.bits < shifted_range) {
                if (verbose)
                    log("  PCIN>>17 refused %s.%s -> %s: RTL sum too narrow (%d bits) for shifted P range (%d bits)\n", log_id(module),
                        log_id(source), log_id(consumer), read.bits, shifted_range);
                continue;
            }
            if (!is_pcin17_read(c, p)) {
                log_pcin17_refused(module, source, consumer, CASCADE_PCIN17_READ_OTHER);
                continue;
            }
            candidates.push_back({source, consumer, mode});
        }
        return pcin17_links_within_cap(module, break_pcin17_loops(module, candidates), plain_chain_cells);
    }

    void log_pcin17_refused(RTLIL::Module *module, RTLIL::Cell *source, RTLIL::Cell *consumer, const char *reason)
    {
        if (verbose)
            log("  PCIN>>17 refused %s.%s -> %s: %s\n", log_id(module), log_id(source), log_id(consumer), reason);
    }

    // A loop of candidates loses one link, the one rule 2 picks for plain
    // links. The cell it entered is then a head, so the cap walk reaches the
    // rest.
    std::vector<Pcin17Link> break_pcin17_loops(RTLIL::Module *module, const std::vector<Pcin17Link> &candidates)
    {
        pool<const Pcin17Link *> dropped;
        // A loop with no register drops the link into the cell first in name order.
        for (const Pcin17Link *link : links_that_break_loops(candidates)) {
            dropped.insert(link);
            if (verbose)
                log("  PCIN>>17 refused %s.%s -> %s: %s\n", log_id(module), log_id(link->source), log_id(link->consumer), CASCADE_LOOP);
        }
        std::vector<Pcin17Link> kept;
        for (const Pcin17Link &candidate : candidates)
            if (!dropped.count(&candidate))
                kept.push_back(candidate);
        return kept;
    }

    // The cells on the longest column that starts at `cell`: through PCIN>>17
    // candidates, and through the plain chain a cell heads. No loop is left.
    static int column_length_from(RTLIL::Cell *cell, const std::vector<Pcin17Link> &candidates,
                                  const dict<RTLIL::Cell *, std::vector<int>> &candidates_out_of, const dict<RTLIL::Cell *, int> &plain_chain_cells,
                                  dict<RTLIL::Cell *, int> &length_of)
    {
        auto known = length_of.find(cell);
        if (known != length_of.end())
            return known->second;
        auto plain = plain_chain_cells.find(cell);
        int below = plain == plain_chain_cells.end() ? 0 : plain->second - 1;
        auto out = candidates_out_of.find(cell);
        if (out != candidates_out_of.end())
            for (int i : out->second)
                below = std::max(below, column_length_from(candidates[i].consumer, candidates, candidates_out_of, plain_chain_cells, length_of));
        return length_of[cell] = below + 1;
    }

    // Rule 3's order for one source's candidates: the consumer whose column
    // below is longest first, equal ones by name.
    static std::vector<int> longest_column_first(std::vector<int> indexes, const std::vector<Pcin17Link> &candidates,
                                                 const dict<RTLIL::Cell *, std::vector<int>> &candidates_out_of,
                                                 const dict<RTLIL::Cell *, int> &plain_chain_cells, dict<RTLIL::Cell *, int> &length_of)
    {
        auto length = [&](int i) { return column_length_from(candidates[i].consumer, candidates, candidates_out_of, plain_chain_cells, length_of); };
        std::sort(indexes.begin(), indexes.end(), [&](int a, int b) {
            if (length(a) != length(b))
                return length(a) > length(b);
            return name_sorts_first(candidates[a].consumer, candidates[b].consumer);
        });
        return indexes;
    }

    // Down each chain from its head. A source's PCOUT goes to the first of its
    // candidates in rule 3's order that fits the cap, and is claimed only then. A candidate that
    // would make the column longer than the cap stays on C, and the count
    // starts again below it. A plain chain the consumer already heads is in the
    // same column. No loop is left, so every candidate is below a head.
    std::vector<Pcin17Link> pcin17_links_within_cap(RTLIL::Module *module, const std::vector<Pcin17Link> &candidates,
                                                    const dict<RTLIL::Cell *, int> &plain_chain_cells)
    {
        int cap = std::max(chain_max, 2);
        dict<RTLIL::Cell *, std::vector<int>> candidates_out_of;
        pool<RTLIL::Cell *> consumers;
        for (int i = 0; i < GetSize(candidates); i++) {
            candidates_out_of[candidates[i].source].push_back(i);
            consumers.insert(candidates[i].consumer);
        }
        std::vector<bool> kept(candidates.size(), false);
        // A cell to walk down from, and how many cells its column holds down to it.
        std::vector<std::pair<RTLIL::Cell *, int>> to_walk;
        pool<RTLIL::Cell *> heads;
        for (auto &candidate : candidates)
            if (!consumers.count(candidate.source) && heads.insert(candidate.source).second)
                to_walk.push_back({candidate.source, 1});
        dict<RTLIL::Cell *, int> length_of;
        // A consumer reads one source, so each cell is walked once.
        while (!to_walk.empty()) {
            RTLIL::Cell *source = to_walk.back().first;
            int depth = to_walk.back().second;
            to_walk.pop_back();
            auto out = candidates_out_of.find(source);
            if (out == candidates_out_of.end())
                continue;
            for (int i : longest_column_first(out->second, candidates, candidates_out_of, plain_chain_cells, length_of)) {
                const Pcin17Link &candidate = candidates[i];
                auto plain = plain_chain_cells.find(candidate.consumer);
                int plain_cells_below = plain == plain_chain_cells.end() ? 0 : plain->second - 1;
                if (pcout_in_use.count(source)) {
                    log_debug("  PCIN>>17 skipped %s.%s -> %s: PCOUT already claimed\n", log_id(module), log_id(source), log_id(candidate.consumer));
                    to_walk.push_back({candidate.consumer, 1});
                } else if (depth + 1 + plain_cells_below > cap) {
                    log_debug("  PCIN>>17 skipped %s.%s -> %s: chain would exceed %d cells\n", log_id(module), log_id(source),
                              log_id(candidate.consumer), cap);
                    to_walk.push_back({candidate.consumer, 1});
                } else {
                    pcout_in_use.insert(source);
                    kept[i] = true;
                    to_walk.push_back({candidate.consumer, depth + 1});
                }
            }
        }
        std::vector<Pcin17Link> links;
        for (int i = 0; i < GetSize(candidates); i++)
            if (kept[i])
                links.push_back(candidates[i]);
        return links;
    }

    // The bits the source's P range needs above bit 17: the head bound
    // drop_narrow_links() uses, less the shift.
    int pcin17_shifted_range(SigMap &sigmap, RTLIL::Cell *source)
    {
        int need = p_range_is_full_port(source, nullptr, false) ? DSPV4_P_WIDTH : bits_for(p_range(sigmap, source, nullptr, 0));
        return need > 17 ? need - 17 : 0;
    }

    // Connect source PCOUT to consumer PCIN, disconnect C, and change the word
    // to MULT_ADD_PCIN17 so the hardware uses the shifted path.
    void make_pcin17_link(RTLIL::Module *module, const Pcin17Link &link)
    {
        RTLIL::Wire *wire = module->addWire(NEW_ID, DSPV4_P_WIDTH);
        link.source->setPort(ID(PCOUT), wire);
        link.consumer->setPort(ID(PCIN), wire);
        link.consumer->unsetPort(ID(C));
        change_mode(link.consumer, PCIN17_WORD.at(link.consumer_mode));
    }

    // Why operand-register absorption stalled, tallied over the whole run and
    // reported at the end. Without this the only symptom is flops left in
    // fabric, with nothing in the log to say which guard refused them.
    dict<std::string, int> absorb_stall;
    // Adders, pre-adders and multiplies left in fabric, by reason.
    dict<std::string, int> leftover_stall;

    // pmgen offers one multiply several times, once per combination of its
    // optional matches, so the same guard can refuse the same cell more than
    // once. Count each reason once per multiply, or the tally reads higher
    // than the number of registers actually left behind.
    pool<std::pair<RTLIL::Cell *, std::string>> stall_counted;

    void note_stall(RTLIL::Cell *mul, const std::string &reason)
    {
        if (stall_counted.insert(std::make_pair(mul, reason)).second)
            absorb_stall[reason]++;
    }
    // The same for the P bank. absorb_stall covers OPERAND chains only, so a
    // stranded OUTPUT register used to leave the summary claiming every stage
    // was absorbed while the flop sat in fabric.
    dict<std::string, int> output_reg_stall;
    // Which modes were inferred, tallied over the whole run. Cell counts alone
    // cannot tell MULT_ACC_C from MULT_ADD_C with the outer add left in fabric,
    // so the mode name is the only record of which way the pass actually went.
    dict<std::string, int> mode_count;
    // The cells this pass call made, the width of the RTL wire each one's P
    // drives, and the mode each one is in now. Kept in memory, not as an
    // attribute, so no netlist changes.
    pool<RTLIL::Cell *> emitted_this_run;
    dict<RTLIL::Cell *, int> result_bits_of;
    dict<RTLIL::Cell *, std::string> mode_name_of;
    // Links the finder dropped itself, each with its reason.
    std::vector<std::pair<CascadeLink, std::string>> finder_refused;
    // Links the rules dropped, counted by reason.
    dict<std::string, int> cascade_stall;
    // Grouping-1 folds given up while the plain link stays, counted by reason.
    // Not refused links, so not in cascade_stall.
    dict<std::string, int> grouping_declined;
    // Step 0: link registers moved into a source's P bank, and the reasons the
    // others stayed, one count per link.
    int registers_moved = 0;
    dict<std::string, int> register_not_moved;
    // The links made and the chains they form, summed over this call's modules,
    // and the cells in the longest of those chains.
    int links_made = 0;
    int chains_made = 0;
    int longest_chain = 0;
    // A walk that runs out of registers has not refused anything, so it is
    // counted apart from absorb_stall -- see WALK_END.
    int absorb_end_none = 0;
    int absorb_end_exhausted = 0;
    // Why something this cell could have held stays in fabric, collected during
    // one offer -- by emit() and by the operand walks -- and printed only where
    // the fold is certain, beside the mode count. A refused offer prints none of
    // it: a later offer decides what really stayed out.
    std::vector<std::string> left_in_fabric;
    std::vector<std::string> walk_counts;
    int walk_end_none = 0;
    int walk_end_exhausted = 0;

    SigMap sigmapper;
    // The inverter already made for each signal in this module, see resolve().
    dict<SigSpec, SigSpec> inverted;
    dict<SigBit, int> bit_users;
    // Which cell drives each bit -- used only to explain why an absorption
    // stalled, so the log can distinguish an unfixable async-reset driver from a
    // bit-sliced operand that a per-bit match could still absorb.
    dict<SigBit, RTLIL::Cell *> bit_driver;
    // Which flop drives each Q bit, and at which offset within that flop's Q.
    //
    // This replaced a dict<SigSpec, Cell*> keyed on the flop's ENTIRE Q. That
    // key only matched when one flop's whole output was bit-for-bit the operand,
    // so a concat of two registers, or a 32-bit operand fed by two 16-bit ones,
    // missed the lookup entirely -- the register was not refused, it was
    // invisible. vtr_bgm absorbed nothing at all for this reason while Synplify
    // absorbed 44 banks, and the diagnostic reported "18 ff / 0 async / 0 comb
    // bits" right before giving up.
    dict<SigBit, std::pair<RTLIL::Cell *, int>> flop_bit;
    // Which cell reads each bit on a D port. Any cell with D and Q, not just the
    // four absorbable flop types, so the diagnostic can name a register the
    // pattern rejected on its type.
    dict<SigBit, RTLIL::Cell *> register_on_bit;
    // Result registers emit() declined, and why. Drained per module once the
    // matcher has finished, so only the ones still in fabric are reported.
    dict<RTLIL::Cell *, std::string> refused_output_reg;
    // Why an offer was refused, recorded against the cell it keeps out of the
    // DSP -- an adder, a pre-adder or the multiply. The first reason wins. A
    // later offer can still absorb the cell, so the reason is counted after
    // the run, and only for cells still in fabric.
    dict<RTLIL::Cell *, std::string> refused_cell;
    void refuse(RTLIL::Cell *cell, const std::string &reason)
    {
        if (cell != nullptr && !refused_cell.count(cell))
            refused_cell[cell] = reason;
    }
    // The same for a register on a DSP result, under its own heading.
    void refuse_register(RTLIL::Cell *reg, const std::string &reason)
    {
        if (reg != nullptr && !refused_output_reg.count(reg))
            refused_output_reg[reg] = reason;
    }
    // AD registers some cell took, for the result-register report above.
    pool<RTLIL::Cell *> ad_reg_taken;
    // A result register offered beside an AD register in an offer that was
    // refused. When a later offer takes the AD register without it, that is
    // why the result register stays in fabric.
    dict<RTLIL::Cell *, RTLIL::Cell *> ad_rival;
    pool<RTLIL::Cell *> absorbed;
    // Operand flops copied into a bank rather than moved into one, because they
    // have other readers. Never removed directly -- swept once userless.
    pool<RTLIL::Cell *> shared_claimed;
    int shared_replicated = 0;
    int shared_dropped = 0;
    // Duplicate accumulator loops folded onto another register before the
    // matcher ran -- see merge_accumulators().
    int acc_merged = 0;
    // Multiplies whose coefficient had a power of two folded back into it
    // before the matcher ran -- see refold_shifted_coefficients().
    int coef_refolded = 0;
    std::vector<RTLIL::Cell *> pending_removal;

    bool verbose = false;
    int chain_max = 0;
    bool pcin17 = true;
    int pcin17_links_made = 0;
    pool<RTLIL::Cell *> pcout_in_use;
    bool owner_names = false;
    int left_soft = 0;
    int absorbed_regs = 0;

} QlDspV4Pass;

// ============================================================================
// QL_DSP4 configuration checks.
//
// The pre-adder result AD is the two's-complement low 32 bits of D +/- (A|B).
// It wraps on overflow and produces no flag: ffb 4.2.5 removed the saturation
// that used to clamp same-sign additions. On the BMULTSEL path AD is truncated
// again, to 18 bits, feeding the multiplier's I0 port.
//
// Neither shows up as an error. The netlist is structurally valid and the
// arithmetic is right for part of the input range, so a value-comparing
// testbench only catches it if the stimulus happens to reach the corner --
// verify_techmap.py's random vectors do not. Warn at synthesis time rather
// than leaving it to silicon.
//
// Runs immediately before dsp4_logical_map.v, where all four producers
// converge (inference, the Synplify bridge, the macro library, direct
// instantiation), so one check covers every route to the cell.
// ============================================================================

// signed_width() is right here as it stands: the check reads the QL_DSP4 ports,
// which the pre-adder treats as signed. The inference pass reads RTL operands,
// which may be unsigned, so it measures them with operand_signed_width().

struct QlDsp4CheckPass : public Pass {
    QlDsp4CheckPass() : Pass("ql_dsp4_check", "warn about QL_DSP4 arithmetic that can silently overflow") {}

    void help() override
    {
        log("\n");
        log("    ql_dsp4_check [selection]\n");
        log("\n");
        log("Warn about QL_DSP4 pre-adder configurations whose result can overflow\n");
        log("silently. The DSP-V4 pre-adder wraps in two's complement and emits no\n");
        log("overflow flag, so whether a design is correct depends on its data range.\n");
        log("\n");
        log("    -max-report N\n");
        log("        detail at most N cells, then summarise (default 10).\n");
        log("\n");
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing QL_DSP4_CHECK pass.\n");

        int max_report = 10;
        size_t argidx;
        for (argidx = 1; argidx < args.size(); argidx++) {
            if (args[argidx] == "-max-report" && argidx + 1 < args.size()) {
                max_report = atoi(args[++argidx].c_str());
                continue;
            }
            break;
        }
        extra_args(args, argidx, design);

        int at_risk = 0, reported = 0, preadd_cells = 0;
        int ce_over = 0, ce_reported = 0;

        // The tile feeds all five CE ports from a 3-input crossbar
        // (vpr.xml: `complete` on dsp.IC0[0..2] -> cea/ceb/cec/ced/cep), so a
        // cell may use at most THREE distinct clock-enable signals. ffb 4.2.5
        // records this as a DRC because the mux sits outside the DSP RTL and so
        // is invisible to the cell's own definition.
        //
        // Only a port whose register is actually enabled consumes a slot: with
        // CREG = 0 the techmap never instantiates the C flops, so CEC drives
        // nothing. Constants do not count either.
        struct CeUse {
            RTLIL::IdString reg_a, reg_b, ce;
            int width;
            const char *name;
        };
        static const CeUse CE_USES[] = {
          // Widest first -- if the limit is exceeded, the widest ports are the
          // ones worth keeping, so they are reported as the survivors.
          {ID(CREG), RTLIL::IdString(), ID(CEC), 50, "C"}, {ID(PREG), ID(MREG), ID(CEP), 50, "P"},   {ID(AREG0), ID(AREG1), ID(CEA), 32, "A"},
          {ID(DREG), RTLIL::IdString(), ID(CED), 27, "D"}, {ID(BREG0), ID(BREG1), ID(CEB), 18, "B"},
        };

        for (auto module : design->selected_modules()) {
            SigMap sigmap(module);
            for (auto cell : module->selected_cells()) {
                if (cell->type != ID(QL_DSP4))
                    continue;
                bool amultsel = cell->getParam(ID(AMULTSEL)).as_bool();
                bool bmultsel = cell->getParam(ID(BMULTSEL)).as_bool();
                if (!amultsel && !bmultsel)
                    continue;
                preadd_cells++;

                RTLIL::Const inmode = cell->getParam(ID(INMODE));
                bool preaddinsel = cell->getParam(ID(PREADDINSEL)).as_bool();
                bool d_active = inmode.extract(2, 1).as_bool();
                bool gated = inmode.extract(1, 1).as_bool();

                // Mirror dsp4_logical_map.v: I1 is the sign-extended B path
                // under PREADDINSEL, else the A path; INMODE[1] zero-gates
                // whichever one PREADDINSEL selected; I0 is D unless INMODE[2]
                // gates it off. A gated operand is a constant zero and cannot
                // push the sum over.
                int w_i0 = d_active ? signed_width(sigmap(cell->getPort(ID(D)))) : 1;
                int w_i1 = 1;
                if (!gated)
                    w_i1 = signed_width(sigmap(cell->getPort(preaddinsel ? ID(B) : ID(A))));

                // D +/- I1 needs one bit more than the wider operand.
                int sum_width = std::max(w_i0, w_i1) + 1;
                const char *op = inmode.extract(3, 1).as_bool() ? "D - " : "D + ";
                const char *rhs = preaddinsel ? "B" : "A";

                // AMULTSEL keeps all 32 bits of AD; BMULTSEL truncates to
                // AD[17:0] for the 18-bit multiplier port, a much lower ceiling.
                int keep = bmultsel ? 18 : 32;
                if (sum_width <= keep)
                    continue;

                at_risk++;
                if (reported >= max_report)
                    continue;
                reported++;
                if (bmultsel)
                    log_warning("%s.%s: DSP-V4 pre-adder %s%s needs %d bits, but BMULTSEL "
                                "feeds the result to the 18-bit multiplier port as AD[17:0]. "
                                "The high bits are discarded silently -- results are correct "
                                "only while |%s%s| < 2^17. Narrow an operand, or pre-add in "
                                "fabric.\n",
                                log_id(module), log_id(cell), op, rhs, sum_width, op, rhs);
                else
                    log_warning("%s.%s: DSP-V4 pre-adder %s%s needs %d bits and AD holds 32. "
                                "The pre-adder wraps in two's complement and raises no overflow "
                                "flag, so results are correct only while the sum stays in the "
                                "32-bit signed range. Narrow an operand to 31 bits, or pre-add "
                                "in fabric.\n",
                                log_id(module), log_id(cell), op, rhs, sum_width);
            }

            // Clock-enable crossbar DRC.
            for (auto cell : module->selected_cells()) {
                if (cell->type != ID(QL_DSP4))
                    continue;
                std::vector<std::pair<SigSpec, const char *>> used;
                std::string kept, dropped;
                for (auto &u : CE_USES) {
                    bool on = cell->hasParam(u.reg_a) && cell->getParam(u.reg_a).as_bool();
                    if (!on && u.reg_b != RTLIL::IdString())
                        on = cell->hasParam(u.reg_b) && cell->getParam(u.reg_b).as_bool();
                    if (!on || !cell->hasPort(u.ce))
                        continue;
                    SigSpec ce = sigmap(cell->getPort(u.ce));
                    if (ce.is_fully_const())
                        ce = SigSpec(State::S1); // a tied enable takes a crossbar input too; all of them are one net
                    bool seen = false;
                    for (auto &p : used)
                        if (p.first == ce) {
                            seen = true;
                            break;
                        }
                    if (!seen)
                        used.push_back({ce, u.name});
                    std::string &tgt = (GetSize(used) <= 3) ? kept : dropped;
                    if (!tgt.empty())
                        tgt += " ";
                    tgt += u.name;
                }
                if (GetSize(used) <= 3)
                    continue;
                ce_over++;
                if (ce_reported >= max_report)
                    continue;
                ce_reported++;
                log_warning("%s.%s: %d distinct clock enables on the DSP's registered "
                            "ports, but the tile crossbar feeds all five CE pins from "
                            "only 3 signals. Keep the widest (%s) inside the DSP and "
                            "move %s back to fabric, or drive the extra ports from an "
                            "enable already in use. A tied-high enable counts as one.\n",
                            log_id(module), log_id(cell), GetSize(used), kept.c_str(), dropped.c_str());
            }
        }

        if (at_risk > reported)
            log_warning("%d further QL_DSP4 pre-adder cell(s) carry the same overflow "
                        "risk; re-run with -max-report to list them.\n",
                        at_risk - reported);
        if (ce_over > ce_reported)
            log_warning("%d further QL_DSP4 cell(s) exceed the 3-signal clock-enable "
                        "limit.\n",
                        ce_over - ce_reported);
        if (preadd_cells)
            log("ql_dsp4_check: %d QL_DSP4 pre-adder cell(s), %d at risk of silent "
                "overflow.\n",
                preadd_cells, at_risk);
        if (ce_over)
            log("ql_dsp4_check: %d QL_DSP4 cell(s) over the 3-signal clock-enable "
                "limit.\n",
                ce_over);
    }

} QlDsp4CheckPass;

// Why the DSP-V4 techmap may refuse a QL_DSP4. The techmap leaves a cell it
// refuses as it is and says nothing, so these repeat its UNSUPPORTED and DRC_FAIL
// rules (dsp4_logical_map.v), read from the cell's parameters and, for the
// enable limit, its enable pins. Keep the two in step.
// A refusal that matches none of them is reported as unexplained, so a rule
// added to the techmap without a message shows up instead of staying silent.
static std::string dspv4_binary(int value, int bits)
{
    std::string text;
    for (int bit = bits - 1; bit >= 0; bit--)
        text += ((value >> bit) & 1) ? '1' : '0';
    return text;
}

static std::vector<std::string> dspv4_refusal_reasons(RTLIL::Cell *cell, const SigMap &sigmap)
{
    auto parameter = [&](RTLIL::IdString id, int fallback) { return cell->hasParam(id) ? cell->getParam(id).as_int() : fallback; };
    int opmode = parameter(ID(OPMODE), 0b000000101);
    int inmode = parameter(ID(INMODE), 0);
    int carryinsel = parameter(ID(CARRYINSEL), 0);
    int alumode = parameter(ID(ALUMODE), 0);
    int use_simd = parameter(ID(USE_SIMD), 0);
    bool use_rss = parameter(ID(USE_RSS), 0) != 0;
    int w_sel = (opmode >> 7) & 3, z_sel = (opmode >> 4) & 7, y_sel = (opmode >> 2) & 3, x_sel = opmode & 3;
    bool uses_p = w_sel == 1 || x_sel == 2 || z_sel == 2 || z_sel == 6;
    bool simd = use_simd != 0;
    int operands = (w_sel == 1 || w_sel == 3) + (x_sel != 0) + (y_sel == 1 || y_sel == 3); // the multiplier counts as two

    std::vector<std::string> reasons;
    // The techmap's UNSUPPORTED rules.
    if (carryinsel != 0 && carryinsel != 2 && carryinsel != 4)
        reasons.push_back(stringf("CARRYINSEL = %s is not a carry source (only 000, 010 and 100 are)", dspv4_binary(carryinsel, 3).c_str()));
    if (carryinsel == 4 && uses_p)
        reasons.push_back("the carry register (CARRYINSEL = 100) with P fed back");
    if (w_sel == 2)
        reasons.push_back("reserved W encoding (W_SEL = 10)");
    if (y_sel == 2)
        reasons.push_back("reserved Y encoding (Y_SEL = 10)");

    // The techmap's design rules (DRC_FAIL).
    if (use_simd == 3)
        reasons.push_back("USE_SIMD = 11, a segmentation that does not exist");
    if (simd && operands > 1)
        reasons.push_back("SIMD with more than one of W, X and Y selected (the multiplier counts as two): the lanes carry into each other");
    if (simd && use_rss)
        reasons.push_back("SIMD with USE_RSS: the RSS reads the result as one value");
    if (simd && carryinsel != 0)
        reasons.push_back("SIMD with a carry-in from CCIN or the carry register (CARRYINSEL != 000): it enters every lane");
    if ((x_sel == 1) != (y_sel == 1))
        reasons.push_back("X = U without Y = V, or Y = V without X = U: U and V make a product only together");
    if (z_sel == 7)
        reasons.push_back("reserved Z encoding (Z_SEL = 111)");
    if (z_sel == 4 && alumode != 0)
        reasons.push_back("MACC_EXT (Z_SEL = 100) with ALUMODE != 00: the 100-bit MACC only adds");

    // More enable nets than the tile's crossbar carries. The techmap counts the
    // enables of the register banks it builds, by net. A constant is a net too.
    struct EnableBank {
        bool used;
        RTLIL::IdString pin;
    };
    const EnableBank banks[] = {
      {parameter(ID(AREG1), 0) || (inmode & 1) || parameter(ID(A_COUT_SEL), 0), ID(CEA)},
      {parameter(ID(BREG1), 0) || ((inmode >> 4) & 1) || parameter(ID(B_COUT_SEL), 0), ID(CEB)},
      {parameter(ID(CREG), 0) != 0, ID(CEC)},
      {parameter(ID(DREG), 0) != 0, ID(CED)},
      {parameter(ID(COUTREG), 0) || parameter(ID(PREG), 0) || uses_p || carryinsel == 4, ID(CEP)},
    };
    std::vector<SigSpec> nets;
    for (auto &bank : banks) {
        if (!bank.used)
            continue;
        // An open pin is connection id 0 in the techmap, the same as a constant 0.
        SigSpec net = cell->hasPort(bank.pin) ? sigmap(cell->getPort(bank.pin)) : SigSpec(State::S0);
        if (std::find(nets.begin(), nets.end(), net) == nets.end())
            nets.push_back(net);
    }
    if (GetSize(nets) > 3)
        reasons.push_back(stringf("%d clock-enable nets on the registers in use, and the tile's crossbar carries three", GetSize(nets)));
    return reasons;
}

struct QlDsp4ExplainPass : public Pass {
    QlDsp4ExplainPass() : Pass("ql_dsp4_explain", "say why the DSP-V4 techmap left a QL_DSP4 as it is") {}

    void help() override
    {
        log("\n");
        log("    ql_dsp4_explain [selection]\n");
        log("\n");
        log("Run after the DSP-V4 techmap. A QL_DSP4 still in the design is one the\n");
        log("techmap refused. Warn for each one with the rules it breaks, read from its\n");
        log("parameters. A cell that breaks none of the known rules is reported as\n");
        log("unexplained.\n");
        log("\n");
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing QL_DSP4_EXPLAIN pass.\n");
        extra_args(args, 1, design);

        for (auto module : design->selected_modules()) {
            SigMap sigmap(module);
            for (auto cell : module->selected_cells()) {
                if (cell->type != ID(QL_DSP4))
                    continue;
                std::vector<std::string> reasons = dspv4_refusal_reasons(cell, sigmap);
                if (reasons.empty()) {
                    log_warning("%s.%s: the DSP-V4 techmap left this QL_DSP4 as it is. No known rule explains it: "
                                "a rule in dsp4_logical_map.v has no message in ql_dsp4_explain.\n",
                                log_id(module), log_id(cell));
                    continue;
                }
                std::string joined;
                for (auto &reason : reasons)
                    joined += (joined.empty() ? "" : "; ") + reason;
                log_warning("%s.%s: the DSP-V4 techmap left this QL_DSP4 as it is. It breaks: %s.\n", log_id(module), log_id(cell), joined.c_str());
            }
        }
    }
} QlDsp4ExplainPass;

// ============================================================================
// ql_dsp4_chain_report -- the longest PCOUT -> PCIN chain of QL_DSP4 cells.
// The cells of one chain must sit in one DSP column, so the device needs a
// column at least that tall.
// ============================================================================

struct Dsp4ChainSummary {
    int links = 0;
    int chains = 0;
    int longest = 0;
};

// For each QL_DSP4 whose PCIN reads another QL_DSP4's PCOUT: that other cell.
static dict<RTLIL::Cell *, RTLIL::Cell *> dsp4_pcin_sources(RTLIL::Module *module)
{
    SigMap sigmap(module);
    dict<RTLIL::SigBit, RTLIL::Cell *> pcout_driver;
    for (auto cell : module->cells())
        if (cell->type == ID(QL_DSP4) && cell->hasPort(ID(PCOUT)))
            for (auto bit : sigmap(cell->getPort(ID(PCOUT))))
                if (bit.wire != nullptr)
                    pcout_driver[bit] = cell;

    dict<RTLIL::Cell *, RTLIL::Cell *> source_of;
    for (auto cell : module->cells()) {
        if (cell->type != ID(QL_DSP4) || !cell->hasPort(ID(PCIN)))
            continue;
        for (auto bit : sigmap(cell->getPort(ID(PCIN)))) {
            if (pcout_driver.count(bit)) {
                source_of[cell] = pcout_driver.at(bit);
                break;
            }
        }
    }
    return source_of;
}

// Cells from the chain head down to `last`, or 0 when the links form a loop.
static int dsp4_chain_length(RTLIL::Cell *last, const dict<RTLIL::Cell *, RTLIL::Cell *> &source_of)
{
    int length = 1;
    for (RTLIL::Cell *cell = last; source_of.count(cell); cell = source_of.at(cell))
        if (++length > GetSize(source_of) + 1)
            return 0;
    return length;
}

static void dsp4_add_module_chains(RTLIL::Module *module, Dsp4ChainSummary &summary)
{
    dict<RTLIL::Cell *, RTLIL::Cell *> source_of = dsp4_pcin_sources(module);
    pool<RTLIL::Cell *> feeds_another;
    for (auto &link : source_of)
        feeds_another.insert(link.second);

    summary.links += GetSize(source_of);
    for (auto &link : source_of) {
        RTLIL::Cell *consumer = link.first;
        int length = dsp4_chain_length(consumer, source_of);
        if (length == 0) {
            log_warning("ql_dsp4_chain_report: %s.%s is in or fed from a PCIN loop; not counted.\n", log_id(module), log_id(consumer));
            continue;
        }
        if (feeds_another.count(consumer))
            continue;
        summary.chains++;
        summary.longest = std::max(summary.longest, length);
        log_debug("  chain of %d ending at %s.%s\n", length, log_id(module), log_id(consumer));
    }
}

struct QlDsp4ChainReportPass : public Pass {
    QlDsp4ChainReportPass() : Pass("ql_dsp4_chain_report", "report the longest QL_DSP4 PCIN chain") {}

    void help() override
    {
        log("\n");
        log("    ql_dsp4_chain_report [selection]\n");
        log("\n");
        log("Report how many QL_DSP4 cells the longest PCIN chain holds. A PCIN\n");
        log("chain follows PCOUT to PCIN wires only. One chain needs one DSP column\n");
        log("at least that tall. The count is taken from the wires alone, so it\n");
        log("covers every producer of QL_DSP4 cells.\n");
        log("\n");
        log("0 means no cascade link. It is not a column height: a lone DSP that\n");
        log("is linked to nothing gives 0. The two slices of a ql_dsp4_macc100 are\n");
        log("joined on CCOUT/CCIN and SIGNCOUT/SIGNCIN, not PCIN, and count as 0.\n");
        log("\n");
        log("Only the module selection is honoured: a selected module is reported\n");
        log("whole, whichever of its cells are selected.\n");
        log("\n");
    }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing QL_DSP4_CHAIN_REPORT pass.\n");
        extra_args(args, 1, design);

        Dsp4ChainSummary summary;
        for (auto module : design->selected_modules())
            dsp4_add_module_chains(module, summary);

        log("ql_dsp4_chain_report: longest DSP chain %d (%d link(s) in %d chain(s))\n", summary.longest, summary.links, summary.chains);
    }

} QlDsp4ChainReportPass;

PRIVATE_NAMESPACE_END
