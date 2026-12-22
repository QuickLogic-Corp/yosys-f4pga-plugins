/*
 *  yosys -- Yosys Open SYnthesis Suite
 *
 *  Copyright (C) 2023  N. Engelhardt <nak@yosyshq.com>
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

#include "kernel/log.h"
#include "kernel/register.h"
#include "kernel/rtlil.h"
#include "kernel/sigtools.h"

#include <algorithm>
#include <cctype>
#include <queue>
#include <set>
#include <tuple>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

// A merged BRAM holds two memories, so it keeps both RTL owners ql_fp_owner recorded
// (newline-separated, sorted).
static void merge_owners(RTLIL::Cell *merged, RTLIL::Cell *bram1, RTLIL::Cell *bram2)
{
    std::set<std::string> owners;
    for (auto bram : {bram1, bram2})
        if (bram->has_attribute(ID(ql_owner))) {
            std::string text = bram->get_string_attribute(ID(ql_owner)) + "\n";
            for (size_t start = 0, end; (end = text.find('\n', start)) != std::string::npos; start = end + 1)
                owners.insert(text.substr(start, end - start));
        }
    if (owners.empty())
        return;
    std::string joined;
    for (auto &owner : owners)
        joined += (&owner == &*owners.begin() ? "" : "\n") + owner;
    // Not set_string_attribute: it erases an empty value, and the top's owner is empty.
    merged->attributes[ID(ql_owner)] = RTLIL::Const(joined);
}

// Which halves share a BRAM must not follow cell order: an unrelated change reorders the cells and
// moves Fmax. Pair the halves that are closest in the hierarchy instead, same clocks first.
// Which half becomes port set 1 follows the key too, so a mixed-width pair can come out as
// A1_X9/A2_X18 or A1_X18/A2_X9; both exist in the architecture.
static std::string pairing_key(RTLIL::Cell *cell, const SigMap &sigmap, std::initializer_list<RTLIL::IdString> clocks)
{
    std::string key;
    for (auto clock : clocks)
        key += (cell->hasPort(clock) ? log_signal(sigmap(cell->getPort(clock))) : "") + std::string(" ");
    // '\' and $flatten only tell private names from public ones; numbers are padded so [2] < [10].
    std::string name = cell->name.str();
    for (size_t i = name.rfind("$flatten", 0) == 0 ? 8 : 0, j; i < name.size(); i = j) {
        for (j = i; j < name.size() && isdigit((unsigned char)name[j]);)
            j++;
        if (j > i)
            key += std::string(j - i < 8 ? 8 - (j - i) : 0, '0') + name.substr(i, j - i);
        else if (name[j++] != '\\')
            key += name[i];
    }
    return key;
}

// Merges the two neighbours (in key order) with the longest common prefix, the earlier pair on a
// tie, until fewer than two are left. A half added to a scope still shifts that scope's later pairs.
template <typename Merge> static void merge_nearest(std::vector<std::pair<std::string, RTLIL::Cell *>> halves, Merge merge)
{
    // Equal keys fall back to the full name, never to cell order.
    std::sort(halves.begin(), halves.end(),
              [](const auto &a, const auto &b) { return a.first != b.first ? a.first < b.first : a.second->name.str() < b.second->name.str(); });
    const size_t count = halves.size();
    std::vector<size_t> before(count), after(count);
    std::vector<bool> done(count, false);
    // (common prefix, count - left, right): the top is the closest pair, the earlier one on a tie.
    std::priority_queue<std::tuple<size_t, size_t, size_t>> closest;
    auto offer = [&](size_t left, size_t right) {
        const std::string &a = halves[left].first, &b = halves[right].first;
        closest.emplace(std::mismatch(a.begin(), a.end(), b.begin(), b.end()).first - a.begin(), count - left, right);
    };
    for (size_t i = 0; i < count; i++) {
        before[i] = i ? i - 1 : count;
        after[i] = i + 1;
        if (i + 1 < count)
            offer(i, i + 1);
    }
    while (!closest.empty()) {
        const size_t left = count - std::get<1>(closest.top()), right = std::get<2>(closest.top());
        closest.pop();
        // Stale: one of the two was merged since this pair was offered.
        if (done[left] || done[right])
            continue;
        merge(halves[left].second, halves[right].second);
        done[left] = done[right] = true;
        const size_t outer_left = before[left], outer_right = after[right];
        if (outer_left < count)
            after[outer_left] = outer_right;
        if (outer_right < count)
            before[outer_right] = outer_left;
        if (outer_left < count && outer_right < count)
            offer(outer_left, outer_right);
    }
}

// ============================================================================

struct QlSDPBramMergeWorker {

    const RTLIL::IdString split_cell_type = ID($__QLF_SDP36K);
    const RTLIL::IdString merged_cell_type = ID($__QLF_SDP36K_MERGED);

    // can be used to record parameter values that have to match on both sides
    typedef dict<RTLIL::IdString, RTLIL::Const> MergeableGroupKeyType;

    RTLIL::Module *module;
    dict<MergeableGroupKeyType, pool<RTLIL::Cell *>> mergeable_groups;
    // Set with -owner_names (synth_quicklogic -owner_table): carry the owners and keep the memory's name.
    bool owner_names;

    QlSDPBramMergeWorker(RTLIL::Module *module, bool owner_names) : module(module), owner_names(owner_names)
    {
        for (RTLIL::Cell *cell : module->selected_cells()) {
            if (cell->type != split_cell_type)
                continue;
            if (!cell->hasParam(ID(OPTION_SPLIT)))
                continue;
            if (cell->getParam(ID(OPTION_SPLIT)) != RTLIL::Const(1, 32))
                continue;
            mergeable_groups[get_key(cell)].insert(cell);
        }
    }

    static MergeableGroupKeyType get_key(RTLIL::Cell *cell)
    {
        MergeableGroupKeyType key;
        // For now, there are no restrictions on which cells can be merged
        (void)cell;
        return key;
    }

    const dict<RTLIL::IdString, RTLIL::IdString> &param_map(bool second)
    {
        static const dict<RTLIL::IdString, RTLIL::IdString> bram1_map = {{ID(INIT), ID(INIT1)},
                                                                         {ID(PORT_W_WIDTH), ID(PORT_A1_WIDTH)},
                                                                         {ID(PORT_R_WIDTH), ID(PORT_B1_WIDTH)},
                                                                         {ID(PORT_W_WR_BE_WIDTH), ID(PORT_A1_WR_BE_WIDTH)}};
        static const dict<RTLIL::IdString, RTLIL::IdString> bram2_map = {{ID(INIT), ID(INIT2)},
                                                                         {ID(PORT_W_WIDTH), ID(PORT_A2_WIDTH)},
                                                                         {ID(PORT_R_WIDTH), ID(PORT_B2_WIDTH)},
                                                                         {ID(PORT_W_WR_BE_WIDTH), ID(PORT_A2_WR_BE_WIDTH)}};

        if (second)
            return bram2_map;
        else
            return bram1_map;
    }

    const dict<RTLIL::IdString, RTLIL::IdString> &port_map(bool second)
    {
        static const dict<RTLIL::IdString, RTLIL::IdString> bram1_map = {
          {ID(PORT_W_CLK), ID(PORT_A1_CLK)},     {ID(PORT_R_CLK), ID(PORT_B1_CLK)},         {ID(PORT_W_ADDR), ID(PORT_A1_ADDR)},
          {ID(PORT_R_ADDR), ID(PORT_B1_ADDR)},   {ID(PORT_W_WR_DATA), ID(PORT_A1_WR_DATA)}, {ID(PORT_W_WR_EN), ID(PORT_A1_WR_EN)},
          {ID(PORT_W_WR_BE), ID(PORT_A1_WR_BE)}, {ID(PORT_R_RD_EN), ID(PORT_B1_RD_EN)},     {ID(PORT_R_RD_DATA), ID(PORT_B1_RD_DATA)}};
        static const dict<RTLIL::IdString, RTLIL::IdString> bram2_map = {
          {ID(PORT_W_CLK), ID(PORT_A2_CLK)},     {ID(PORT_R_CLK), ID(PORT_B2_CLK)},         {ID(PORT_W_ADDR), ID(PORT_A2_ADDR)},
          {ID(PORT_R_ADDR), ID(PORT_B2_ADDR)},   {ID(PORT_W_WR_DATA), ID(PORT_A2_WR_DATA)}, {ID(PORT_W_WR_EN), ID(PORT_A2_WR_EN)},
          {ID(PORT_W_WR_BE), ID(PORT_A2_WR_BE)}, {ID(PORT_R_RD_EN), ID(PORT_B2_RD_EN)},     {ID(PORT_R_RD_DATA), ID(PORT_B2_RD_DATA)}};

        if (second)
            return bram2_map;
        else
            return bram1_map;
    }

    void merge_brams(RTLIL::Cell *bram1, RTLIL::Cell *bram2)
    {

        // Create the new cell
        RTLIL::Cell *merged = module->addCell(NEW_ID, merged_cell_type);
        log_debug("Merging split BRAM cells %s and %s -> %s\n", log_id(bram1->name), log_id(bram2->name), log_id(merged->name));

        for (auto &it : param_map(false)) {
            if (bram1->hasParam(it.first))
                merged->setParam(it.second, bram1->getParam(it.first));
        }
        for (auto &it : param_map(true)) {
            if (bram2->hasParam(it.first))
                merged->setParam(it.second, bram2->getParam(it.first));
        }

        for (auto &it : port_map(false)) {
            if (bram1->hasPort(it.first))
                merged->setPort(it.second, bram1->getPort(it.first));
            else
                log_error("Can't find port %s on cell %s!\n", log_id(it.first), log_id(bram1->name));
        }
        for (auto &it : port_map(true)) {
            if (bram2->hasPort(it.first))
                merged->setPort(it.second, bram2->getPort(it.first));
            else
                log_error("Can't find port %s on cell %s!\n", log_id(it.first), log_id(bram2->name));
        }
        merged->attributes = bram1->attributes;
        for (auto attr : bram2->attributes)
            if (!merged->has_attribute(attr.first))
                merged->attributes.insert(attr);
        if (!owner_names) {
            // Remove the old cells
            module->remove(bram1);
            module->remove(bram2);
            return;
        }
        merge_owners(merged, bram1, bram2);

        // memory_libmap names each BRAM after its memory (core.u_mem.mem.0.0, or
        // $flatten\core.\u_rom.$...0.0 for a private one); keep it, so synth_ql can still
        // place the BRAM in the memory's RTL instance.
        RTLIL::IdString name = bram1->name;

        // Remove the old cells
        module->remove(bram1);
        module->remove(bram2);

        module->rename(merged, name);
    }

    void merge_bram_groups()
    {
        SigMap sigmap(module);
        for (auto &it : mergeable_groups) {
            std::vector<std::pair<std::string, RTLIL::Cell *>> halves;
            for (RTLIL::Cell *cell : it.second)
                halves.emplace_back(pairing_key(cell, sigmap, {ID(PORT_W_CLK), ID(PORT_R_CLK)}), cell);
            merge_nearest(halves, [&](RTLIL::Cell *bram1, RTLIL::Cell *bram2) { merge_brams(bram1, bram2); });
        }
    }
};

struct QlSDPBramMergePass : public Pass {

    QlSDPBramMergePass() : Pass("ql_sdpbram_merge", "Infers QuickLogic k6n10f BRAM pairs that can operate independently") {}

    void help() override
    {
        //   |---v---|---v---|---v---|---v---|---v---|---v---|---v---|---v---|---v---|---v---|
        log("\n");
        log("    ql_sdpbram_merge [options] [selection]\n");
        log("\n");
        log("    This pass identifies k6n10f 18K BRAM cells and packs pairs of them together\n");
        log("    into a TDP36K cell operating in split mode\n");
        log("\n");
        log("    -owner_names\n");
        log("        keep the first memory's cell name on the merged cell and carry both\n");
        log("        ql_owner attributes (synth_quicklogic -owner_table).\n");
        log("\n");
    }

    bool replace_existing_pass() const override { return true; }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing QL_SDPBRAM_MERGE pass.\n");

        bool owner_names = false;
        size_t argidx;
        for (argidx = 1; argidx < args.size(); argidx++) {
            if (args[argidx] == "-owner_names") {
                owner_names = true;
                continue;
            }
            break;
        }
        extra_args(args, argidx, design);

        for (RTLIL::Module *module : design->selected_modules()) {
            QlSDPBramMergeWorker worker(module, owner_names);
            worker.merge_bram_groups();
        }
    }

} QlSDPBramMergePass;

struct QlTDPBramMergeWorker {

    const RTLIL::IdString split_cell_type = ID($__QLF_TDP36K);
    const RTLIL::IdString merged_cell_type = ID($__QLF_TDP36K_MERGED);

    // can be used to record parameter values that have to match on both sides
    typedef dict<RTLIL::IdString, RTLIL::Const> MergeableGroupKeyType;

    RTLIL::Module *module;
    dict<MergeableGroupKeyType, pool<RTLIL::Cell *>> mergeable_groups;
    // Set with -owner_names (synth_quicklogic -owner_table): carry the owners and keep the memory's name.
    bool owner_names;

    QlTDPBramMergeWorker(RTLIL::Module *module, bool owner_names) : module(module), owner_names(owner_names)
    {
        for (RTLIL::Cell *cell : module->selected_cells()) {
            if (cell->type != split_cell_type)
                continue;
            if (!cell->hasParam(ID(OPTION_SPLIT)))
                continue;
            if (cell->getParam(ID(OPTION_SPLIT)) != RTLIL::Const(1, 32))
                continue;
            mergeable_groups[get_key(cell)].insert(cell);
        }
    }

    static MergeableGroupKeyType get_key(RTLIL::Cell *cell)
    {
        MergeableGroupKeyType key;
        // For now, there are no restrictions on which cells can be merged
        (void)cell;
        return key;
    }

    const dict<RTLIL::IdString, RTLIL::IdString> &param_map(bool second)
    {
        static const dict<RTLIL::IdString, RTLIL::IdString> bram1_map = {{ID(INIT), ID(INIT1)},
                                                                         {ID(PORT_A_WIDTH), ID(PORT_A1_WIDTH)},
                                                                         {ID(PORT_B_WIDTH), ID(PORT_B1_WIDTH)},
                                                                         {ID(PORT_A_WR_BE_WIDTH), ID(PORT_A1_WR_BE_WIDTH)},
                                                                         {ID(PORT_B_WR_BE_WIDTH), ID(PORT_B1_WR_BE_WIDTH)}};
        static const dict<RTLIL::IdString, RTLIL::IdString> bram2_map = {{ID(INIT), ID(INIT2)},
                                                                         {ID(PORT_A_WIDTH), ID(PORT_A2_WIDTH)},
                                                                         {ID(PORT_B_WIDTH), ID(PORT_B2_WIDTH)},
                                                                         {ID(PORT_A_WR_BE_WIDTH), ID(PORT_A2_WR_BE_WIDTH)},
                                                                         {ID(PORT_B_WR_BE_WIDTH), ID(PORT_B2_WR_BE_WIDTH)}};

        if (second)
            return bram2_map;
        else
            return bram1_map;
    }

    const dict<RTLIL::IdString, RTLIL::IdString> &port_map(bool second)
    {
        static const dict<RTLIL::IdString, RTLIL::IdString> bram1_map = {
          {ID(PORT_A_CLK), ID(PORT_A1_CLK)},         {ID(PORT_B_CLK), ID(PORT_B1_CLK)},         {ID(PORT_A_CLK_EN), ID(PORT_A1_CLK_EN)},
          {ID(PORT_B_CLK_EN), ID(PORT_B1_CLK_EN)},   {ID(PORT_A_ADDR), ID(PORT_A1_ADDR)},       {ID(PORT_B_ADDR), ID(PORT_B1_ADDR)},
          {ID(PORT_A_WR_DATA), ID(PORT_A1_WR_DATA)}, {ID(PORT_B_WR_DATA), ID(PORT_B1_WR_DATA)}, {ID(PORT_A_WR_EN), ID(PORT_A1_WR_EN)},
          {ID(PORT_B_WR_EN), ID(PORT_B1_WR_EN)},     {ID(PORT_A_WR_BE), ID(PORT_A1_WR_BE)},     {ID(PORT_B_WR_BE), ID(PORT_B1_WR_BE)},
          {ID(PORT_A_RD_DATA), ID(PORT_A1_RD_DATA)}, {ID(PORT_B_RD_DATA), ID(PORT_B1_RD_DATA)}};
        static const dict<RTLIL::IdString, RTLIL::IdString> bram2_map = {
          {ID(PORT_A_CLK), ID(PORT_A2_CLK)},         {ID(PORT_B_CLK), ID(PORT_B2_CLK)},         {ID(PORT_A_CLK_EN), ID(PORT_A2_CLK_EN)},
          {ID(PORT_B_CLK_EN), ID(PORT_B2_CLK_EN)},   {ID(PORT_A_ADDR), ID(PORT_A2_ADDR)},       {ID(PORT_B_ADDR), ID(PORT_B2_ADDR)},
          {ID(PORT_A_WR_DATA), ID(PORT_A2_WR_DATA)}, {ID(PORT_B_WR_DATA), ID(PORT_B2_WR_DATA)}, {ID(PORT_A_WR_EN), ID(PORT_A2_WR_EN)},
          {ID(PORT_B_WR_EN), ID(PORT_B2_WR_EN)},     {ID(PORT_A_WR_BE), ID(PORT_A2_WR_BE)},     {ID(PORT_B_WR_BE), ID(PORT_B2_WR_BE)},
          {ID(PORT_A_RD_DATA), ID(PORT_A2_RD_DATA)}, {ID(PORT_B_RD_DATA), ID(PORT_B2_RD_DATA)}};

        if (second)
            return bram2_map;
        else
            return bram1_map;
    }

    void merge_brams(RTLIL::Cell *bram1, RTLIL::Cell *bram2)
    {

        // Create the new cell
        RTLIL::Cell *merged = module->addCell(NEW_ID, merged_cell_type);
        log_debug("Merging split BRAM cells %s and %s -> %s\n", log_id(bram1->name), log_id(bram2->name), log_id(merged->name));

        for (auto &it : param_map(false)) {
            if (bram1->hasParam(it.first))
                merged->setParam(it.second, bram1->getParam(it.first));
        }
        for (auto &it : param_map(true)) {
            if (bram2->hasParam(it.first))
                merged->setParam(it.second, bram2->getParam(it.first));
        }

        for (auto &it : port_map(false)) {
            if (bram1->hasPort(it.first))
                merged->setPort(it.second, bram1->getPort(it.first));
            else
                log_error("Can't find port %s on cell %s!\n", log_id(it.first), log_id(bram1->name));
        }
        for (auto &it : port_map(true)) {
            if (bram2->hasPort(it.first))
                merged->setPort(it.second, bram2->getPort(it.first));
            else
                log_error("Can't find port %s on cell %s!\n", log_id(it.first), log_id(bram2->name));
        }
        merged->attributes = bram1->attributes;
        for (auto attr : bram2->attributes)
            if (!merged->has_attribute(attr.first))
                merged->attributes.insert(attr);
        if (!owner_names) {
            // Remove the old cells
            module->remove(bram1);
            module->remove(bram2);
            return;
        }
        merge_owners(merged, bram1, bram2);

        // memory_libmap names each BRAM after its memory (core.u_mem.mem.0.0, or
        // $flatten\core.\u_rom.$...0.0 for a private one); keep it, so synth_ql can still
        // place the BRAM in the memory's RTL instance.
        RTLIL::IdString name = bram1->name;

        // Remove the old cells
        module->remove(bram1);
        module->remove(bram2);

        module->rename(merged, name);
    }

    void merge_bram_groups()
    {
        SigMap sigmap(module);
        for (auto &it : mergeable_groups) {
            std::vector<std::pair<std::string, RTLIL::Cell *>> halves;
            for (RTLIL::Cell *cell : it.second)
                halves.emplace_back(pairing_key(cell, sigmap, {ID(PORT_A_CLK), ID(PORT_B_CLK)}), cell);
            merge_nearest(halves, [&](RTLIL::Cell *bram1, RTLIL::Cell *bram2) { merge_brams(bram1, bram2); });
        }
    }
};

struct QlTDPBramMergePass : public Pass {

    QlTDPBramMergePass() : Pass("ql_tdpbram_merge", "Infers QuickLogic k6n10f BRAM pairs that can operate independently") {}

    void help() override
    {
        //   |---v---|---v---|---v---|---v---|---v---|---v---|---v---|---v---|---v---|---v---|
        log("\n");
        log("    ql_tdpbram_merge [options] [selection]\n");
        log("\n");
        log("    This pass identifies k6n10f 18K BRAM cells and packs pairs of them together\n");
        log("    into a TDP36K cell operating in split mode\n");
        log("\n");
        log("    -owner_names\n");
        log("        keep the first memory's cell name on the merged cell and carry both\n");
        log("        ql_owner attributes (synth_quicklogic -owner_table).\n");
        log("\n");
    }

    bool replace_existing_pass() const override { return true; }

    void execute(std::vector<std::string> args, RTLIL::Design *design) override
    {
        log_header(design, "Executing QL_TDPBRAM_MERGE pass.\n");

        bool owner_names = false;
        size_t argidx;
        for (argidx = 1; argidx < args.size(); argidx++) {
            if (args[argidx] == "-owner_names") {
                owner_names = true;
                continue;
            }
            break;
        }
        extra_args(args, argidx, design);

        for (RTLIL::Module *module : design->selected_modules()) {
            QlTDPBramMergeWorker worker(module, owner_names);
            worker.merge_bram_groups();
        }
    }

} QlTDPBramMergePass;

PRIVATE_NAMESPACE_END
