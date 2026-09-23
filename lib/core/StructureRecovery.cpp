#include "cobra/core/StructureRecovery.h"
#include "cobra/core/BitWidth.h"
#include "cobra/core/Expr.h"
#include "cobra/core/ExprUtils.h"
#include "cobra/core/SemilinearIR.h"
#include "cobra/core/SignatureChecker.h"
#include "cobra/core/Trace.h"
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cobra {

    namespace {

        struct RecoveryTerm
        {
            uint64_t coeff;
            uint64_t mask;
            AtomId atom_id;
            bool consumed = false;
            bool decomposable = true;
        };

        /// Find or create a bare-variable atom for the given variable index.
        AtomId FindOrCreateBareAtom(SemilinearIR &ir, const Expr &basis) {
            for (size_t k = 0; k < ir.atom_table.size(); ++k) {
                const auto &info = ir.atom_table[k];
                if (info.original_subtree->kind == basis.kind) {
                    if (basis.kind == Expr::Kind::kVariable
                        && info.original_subtree->var_index == basis.var_index)
                    {
                        return static_cast< AtomId >(k);
                    }
                    if (StructuralHash(*info.original_subtree) == StructuralHash(basis)) {
                        return static_cast< AtomId >(k);
                    }
                }
            }
            return CreateAtom(ir, CloneExpr(basis), OperatorFamily::kMixed);
        }

        /// Find or create an atom for `Var(var_idx) & Constant(mask)`,
        /// or a bare `Var(var_idx)` when mask == kMod. Prevents
        /// FlattenComplexAtoms from emitting duplicate canonical atoms
        /// when multiple complex atoms flatten to the same shape.
        AtomId FindOrCreateMaskedVariableAtom(
            SemilinearIR &ir, GlobalVarIdx var_idx, uint64_t mask, uint64_t mod_mask
        ) {
            const bool kBare = (mask == mod_mask);
            for (size_t k = 0; k < ir.atom_table.size(); ++k) {
                const auto &subtree = *ir.atom_table[k].original_subtree;
                if (kBare) {
                    if (subtree.kind == Expr::Kind::kVariable && subtree.var_index == var_idx) {
                        return static_cast< AtomId >(k);
                    }
                    continue;
                }
                if (subtree.kind != Expr::Kind::kAnd || subtree.children.size() != 2) {
                    continue;
                }
                const auto &lhs = *subtree.children[0];
                const auto &rhs = *subtree.children[1];
                if (lhs.kind == Expr::Kind::kVariable && lhs.var_index == var_idx
                    && rhs.kind == Expr::Kind::kConstant && rhs.constant_val == mask)
                {
                    return static_cast< AtomId >(k);
                }
                if (rhs.kind == Expr::Kind::kVariable && rhs.var_index == var_idx
                    && lhs.kind == Expr::Kind::kConstant && lhs.constant_val == mask)
                {
                    return static_cast< AtomId >(k);
                }
            }
            auto expr = kBare ? Expr::Variable(var_idx)
                              : Expr::BitwiseAnd(Expr::Variable(var_idx), Expr::Constant(mask));
            return CreateAtom(ir, std::move(expr), OperatorFamily::kAnd);
        }

        /// Rebuild ir.terms from basis groups + non-group terms.
        void RebuildTerms(
            SemilinearIR &ir,
            const std::unordered_map< uint64_t, std::vector< RecoveryTerm > > &basis_groups,
            const std::vector< bool > &in_group
        ) {
            const uint64_t kMod = Bitmask(ir.bitwidth);
            std::vector< WeightedAtom > new_terms;

            for (size_t i = 0; i < ir.terms.size(); ++i) {
                if (!in_group[i]) { new_terms.push_back(ir.terms[i]); }
            }
            for (const auto &[hash, entries] : basis_groups) {
                for (const auto &e : entries) {
                    if (e.consumed || e.coeff == 0) { continue; }
                    new_terms.push_back({ .coeff = e.coeff & kMod, .atom_id = e.atom_id });
                }
            }

            std::unordered_map< AtomId, uint64_t > merged;
            for (const auto &t : new_terms) {
                merged[t.atom_id] = (merged[t.atom_id] + t.coeff) & kMod;
            }

            ir.terms.clear();
            for (const auto &[aid, coeff] : merged) {
                if (coeff != 0) { ir.terms.push_back({ .coeff = coeff, .atom_id = aid }); }
            }
            std::sort(
                ir.terms.begin(), ir.terms.end(),
                [](const WeightedAtom &a, const WeightedAtom &b) {
                    return a.atom_id < b.atom_id;
                }
            );
        }

    } // namespace

    void RecoverStructure(SemilinearIR &ir) {
        COBRA_TRACE("StructRecovery", "RecoverStructure: terms={}", ir.terms.size());
        if (ir.terms.size() < 2) { return; }

        const uint64_t kMod = Bitmask(ir.bitwidth);

        // Decompose and group by basis.
        std::unordered_map< uint64_t, std::vector< RecoveryTerm > > basis_groups;
        std::unordered_map< uint64_t, const Expr * > basis_repr;
        std::vector< bool > in_group(ir.terms.size(), false);

        for (size_t i = 0; i < ir.terms.size(); ++i) {
            const auto &term = ir.terms[i];
            auto decomp      = DecomposeAtom(ir.atom_table[term.atom_id], kMod);
            if (!decomp.valid) { continue; }

            in_group[i] = true;
            basis_repr.emplace(decomp.basis_hash, decomp.basis);
            basis_groups[decomp.basis_hash].push_back(
                { .coeff = term.coeff, .mask = decomp.mask, .atom_id = term.atom_id }
            );
        }

        bool any_changed = false;

        for (auto &[hash, entries] : basis_groups) {
            if (entries.size() < 2) { continue; }
            const Expr *basis = basis_repr.at(hash);

            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].consumed) { continue; }
                for (size_t j = i + 1; j < entries.size(); ++j) {
                    if (entries[j].consumed) { continue; }

                    auto &a = entries[i];
                    auto &b = entries[j];
                    if (!a.decomposable || !b.decomposable) { continue; }

                    // A bare basis can hide a complementary-mask pair:
                    //   p*(m&x) + q*x
                    // = (p+q)*(m&x) + q*((~m)&x).
                    // When p == -2*q, the two effective coefficients are
                    // opposites and the result is a scaled XOR. Recover it
                    // directly instead of increasing the IR term count.
                    auto *masked = a.mask == kMod ? &b : &a;
                    auto *bare   = a.mask == kMod ? &a : &b;
                    if (bare->mask == kMod && masked->mask != kMod
                        && ((masked->coeff + 2 * bare->coeff) & kMod) == 0)
                    {
                        const uint64_t mask       = masked->mask;
                        const uint64_t complement = (~mask) & kMod;
                        const uint64_t original_constant =
                            (ir.constant - bare->coeff * mask) & kMod;
                        const uint64_t complement_constant =
                            (original_constant - bare->coeff) & kMod;
                        const bool use_complement =
                            (complement_constant == 0 && original_constant != 0)
                            || ((complement_constant == 0) == (original_constant == 0)
                                && std::popcount(complement) < std::popcount(mask));

                        const uint64_t xor_mask = use_complement ? complement : mask;
                        const uint64_t xor_coeff =
                            use_complement ? (0 - bare->coeff) & kMod : bare->coeff;
                        auto xor_expr =
                            Expr::BitwiseXor(Expr::Constant(xor_mask), CloneExpr(*basis));
                        masked->atom_id =
                            CreateAtom(ir, std::move(xor_expr), OperatorFamily::kXor);
                        masked->coeff        = xor_coeff;
                        masked->mask         = kMod;
                        masked->decomposable = false;
                        bare->consumed       = true;
                        ir.constant = use_complement ? complement_constant : original_constant;
                        any_changed = true;
                        COBRA_TRACE(
                            "StructRecovery", "Bare-mask XOR recovery: mask={:#x} coeff={}",
                            xor_mask, xor_coeff
                        );
                        break;
                    }

                    // Check for complementary masks.
                    if ((a.mask | b.mask) != kMod) { continue; }
                    if ((a.mask & b.mask) != 0) { continue; }

                    // XOR recovery: m*(c&x) + (-m)*((~c)&x) = -m*(c^x) + m*c
                    //
                    // Choose which entry provides the XOR constant to
                    // minimize the additive constant (prefer the mask
                    // with fewer set bits — the resulting m*c is
                    // smaller, and when m*c == 0 the constant vanishes).
                    if (((a.coeff + b.coeff) & kMod) == 0) {
                        // std::popcount, not __builtin_popcountll: the latter
                        // is a GCC/Clang extension with no MSVC equivalent.
                        auto &src =
                            (std::popcount(a.mask) <= std::popcount(b.mask)) ? a : b;
                        auto &dst = (&src == &a) ? b : a;

                        const uint64_t kM = src.coeff;
                        const uint64_t kC = src.mask;

                        auto xor_expr = Expr::BitwiseXor(Expr::Constant(kC), CloneExpr(*basis));
                        AtomId xor_id =
                            CreateAtom(ir, std::move(xor_expr), OperatorFamily::kXor);

                        src.coeff        = dst.coeff; // = -m
                        src.atom_id      = xor_id;
                        src.mask         = kMod;
                        src.decomposable = false;
                        dst.consumed     = true;

                        ir.constant = (ir.constant + (kM * kC)) & kMod;
                        any_changed = true;
                        COBRA_TRACE(
                            "StructRecovery", "XOR recovery: mask={:#x} coeff={}", kC, dst.coeff
                        );
                        break;
                    }

                    // Mask elimination: a*(c&x) + b*((~c)&x) = (a-b)*(c&x) + b*x
                    const uint64_t kDiff = (a.coeff - b.coeff) & kMod;
                    if (kDiff != 0) {
                        a.coeff     = kDiff;
                        AtomId bare = FindOrCreateBareAtom(ir, *basis);
                        b.atom_id   = bare;
                        b.mask      = kMod;
                        any_changed = true;
                        COBRA_TRACE(
                            "StructRecovery",
                            "Mask elimination: mask={:#x} diff_coeff={} bare_coeff={}", a.mask,
                            kDiff, b.coeff
                        );
                        break;
                    }
                }
            }
        }

        if (!any_changed) {
            COBRA_TRACE("StructRecovery", "RecoverStructure: no changes");
            return;
        }

        RebuildTerms(ir, basis_groups, in_group);
        COBRA_TRACE("StructRecovery", "RecoverStructure: refined to {} terms", ir.terms.size());
    }

    void CoalesceTerms(SemilinearIR &ir) {
        COBRA_TRACE("StructRecovery", "CoalesceTerms: terms={}", ir.terms.size());
        if (ir.terms.size() < 2) { return; }

        const uint64_t kMod = Bitmask(ir.bitwidth);

        // Decompose and group by basis — only single-variable basis.
        struct GroupTerm
        {
            uint64_t coeff;
            uint64_t mask;
            AtomId atom_id;
        };

        std::unordered_map< uint64_t, std::vector< GroupTerm > > basis_groups;
        std::unordered_map< uint64_t, const Expr * > basis_repr;
        std::vector< bool > in_group(ir.terms.size(), false);

        for (size_t i = 0; i < ir.terms.size(); ++i) {
            const auto &term = ir.terms[i];
            auto decomp      = DecomposeAtom(ir.atom_table[term.atom_id], kMod);
            if (!decomp.valid) { continue; }
            if (decomp.basis->kind != Expr::Kind::kVariable) { continue; }

            in_group[i] = true;
            basis_repr.emplace(decomp.basis_hash, decomp.basis);
            basis_groups[decomp.basis_hash].push_back(
                { .coeff = term.coeff, .mask = decomp.mask, .atom_id = term.atom_id }
            );
        }

        bool any_changed = false;

        for (auto &[hash, entries] : basis_groups) {
            if (entries.size() < 2) { continue; }
            const Expr *basis = basis_repr.at(hash);

            // Compute per-bit effective coefficient:
            // eff[i] = sum(c_k * ((m_k >> i) & 1)) mod 2^bw
            std::vector< uint64_t > eff(ir.bitwidth, 0);
            for (uint32_t bit = 0; bit < ir.bitwidth; ++bit) {
                for (const auto &t : entries) {
                    if (((t.mask >> bit) & 1) != 0) { eff[bit] = (eff[bit] + t.coeff) & kMod; }
                }
            }

            // Group bits by effective coefficient → partitions.
            std::unordered_map< uint64_t, uint64_t > coeff_to_mask;
            for (uint32_t bit = 0; bit < ir.bitwidth; ++bit) {
                if (eff[bit] != 0) { coeff_to_mask[eff[bit]] |= (1ULL << bit); }
            }

            // If the new partition count >= current term count, no improvement.
            if (coeff_to_mask.size() >= entries.size()) { continue; }

            COBRA_TRACE(
                "StructRecovery", "CoalesceTerms: group var={} old_terms={} new_terms={}",
                basis->var_index, entries.size(), coeff_to_mask.size()
            );

            // Replace group with new terms.
            // Mark old entries as needing removal.
            for (auto &e : entries) { e.atom_id = UINT32_MAX; }

            // Create new terms for each partition.
            for (const auto &[coeff, mask] : coeff_to_mask) {
                AtomId aid{};
                if (mask == kMod) {
                    aid = FindOrCreateBareAtom(ir, *basis);
                } else {
                    auto and_expr = Expr::BitwiseAnd(CloneExpr(*basis), Expr::Constant(mask));
                    aid           = CreateAtom(ir, std::move(and_expr), OperatorFamily::kAnd);
                }
                entries.push_back({ .coeff = coeff, .mask = mask, .atom_id = aid });
            }

            any_changed = true;
        }

        if (!any_changed) {
            COBRA_TRACE("StructRecovery", "CoalesceTerms: no changes");
            return;
        }

        // Rebuild terms: skip entries with atom_id == UINT32_MAX (marked for removal).
        std::vector< WeightedAtom > new_terms;
        for (size_t i = 0; i < ir.terms.size(); ++i) {
            if (!in_group[i]) { new_terms.push_back(ir.terms[i]); }
        }
        for (const auto &[hash, entries] : basis_groups) {
            for (const auto &e : entries) {
                if (e.atom_id == UINT32_MAX || e.coeff == 0) { continue; }
                new_terms.push_back({ .coeff = e.coeff & kMod, .atom_id = e.atom_id });
            }
        }

        // Merge duplicate atom_ids.
        std::unordered_map< AtomId, uint64_t > merged;
        for (const auto &t : new_terms) {
            merged[t.atom_id] = (merged[t.atom_id] + t.coeff) & kMod;
        }

        ir.terms.clear();
        for (const auto &[aid, coeff] : merged) {
            if (coeff != 0) { ir.terms.push_back({ .coeff = coeff, .atom_id = aid }); }
        }
        std::sort(
            ir.terms.begin(), ir.terms.end(),
            [](const WeightedAtom &a, const WeightedAtom &b) { return a.atom_id < b.atom_id; }
        );

        COBRA_TRACE("StructRecovery", "CoalesceTerms: refined to {} terms", ir.terms.size());
    }

    bool FlattenComplexAtoms(SemilinearIR &ir) {
        COBRA_TRACE("StructRecovery", "FlattenComplexAtoms: terms={}", ir.terms.size());

        const uint64_t kMod = Bitmask(ir.bitwidth);

        std::vector< WeightedAtom > new_terms;
        uint64_t added_constant = 0;
        bool any_flattened      = false;

        for (const auto &term : ir.terms) {
            const auto &info = ir.atom_table[term.atom_id];

            // Skip bare variables — already canonical.
            if (info.original_subtree->kind == Expr::Kind::kVariable) {
                new_terms.push_back(term);
                continue;
            }

            // Skip atoms with var & const form — already canonical.
            auto decomp = DecomposeAtom(info, kMod);
            if (decomp.valid && decomp.basis->kind == Expr::Kind::kVariable) {
                new_terms.push_back(term);
                continue;
            }

            // Only flatten single-variable atoms without shifts.
            // Shifts mix bits across positions, breaking the per-bit
            // decomposition f(x) = f(0) + (x & pass) - (x & invert).
            if (info.key.support.size() != 1
                || ContainsType(*info.original_subtree, Expr::Kind::kShr))
            {
                new_terms.push_back(term);
                continue;
            }

            // Copy values we need before CreateAtom potentially reallocs atom_table.
            const auto kVarIdx  = info.key.support[0];
            const auto kVecSize = static_cast< size_t >(kVarIdx) + 1;

            // Evaluate atom at x=0 and x=UINT64_MAX.
            std::vector< uint64_t > vals(kVecSize, 0);
            const uint64_t kZeroVal =
                EvalExpr(*info.original_subtree, vals, ir.bitwidth) & kMod;
            vals[kVarIdx] = kMod;
            const uint64_t kOnesVal =
                EvalExpr(*info.original_subtree, vals, ir.bitwidth) & kMod;

            const uint64_t kPassMask   = kOnesVal & ~kZeroVal;
            const uint64_t kInvertMask = kZeroVal & ~kOnesVal;

            // Constant contribution: coeff * f(0)
            added_constant = (added_constant + (term.coeff * kZeroVal)) & kMod;

            // +coeff * (x & pass_mask)
            if (kPassMask != 0) {
                AtomId pass_id = FindOrCreateMaskedVariableAtom(ir, kVarIdx, kPassMask, kMod);
                new_terms.push_back({ .coeff = term.coeff, .atom_id = pass_id });
            }

            // -coeff * (x & invert_mask)
            if (kInvertMask != 0) {
                AtomId inv_id = FindOrCreateMaskedVariableAtom(ir, kVarIdx, kInvertMask, kMod);
                const uint64_t kNegCoeff = ModNeg(term.coeff, ir.bitwidth);
                new_terms.push_back({ .coeff = kNegCoeff, .atom_id = inv_id });
            }

            any_flattened = true;
        }

        if (!any_flattened) {
            COBRA_TRACE("StructRecovery", "FlattenComplexAtoms: no changes");
            return false;
        }

        ir.constant = (ir.constant + added_constant) & kMod;

        // Merge duplicate atom_ids.
        std::unordered_map< AtomId, uint64_t > merged;
        for (const auto &t : new_terms) {
            merged[t.atom_id] = (merged[t.atom_id] + t.coeff) & kMod;
        }

        ir.terms.clear();
        for (const auto &[aid, coeff] : merged) {
            if (coeff != 0) { ir.terms.push_back({ .coeff = coeff, .atom_id = aid }); }
        }
        std::sort(
            ir.terms.begin(), ir.terms.end(),
            [](const WeightedAtom &a, const WeightedAtom &b) { return a.atom_id < b.atom_id; }
        );

        COBRA_TRACE(
            "StructRecovery", "FlattenComplexAtoms: flattened to {} terms", ir.terms.size()
        );
        return true;
    }

} // namespace cobra
