#pragma once

#include "cobra/core/Classification.h"
#include "cobra/core/Evaluator.h"
#include "cobra/core/Expr.h"
#include "cobra/core/PassContract.h"
#include "cobra/core/Result.h"
#include "cobra/core/SimplifyOutcome.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cobra {

    struct Options
    {
        uint32_t bitwidth                 = 64;
        uint32_t max_vars                 = 16;
        bool spot_check                   = true;
        bool enable_bitwise_decomposition = true;
        StructuralFlag structural_flags   = static_cast< StructuralFlag >(0);
        Evaluator evaluator;
        // Stop once a result at or below this weighted expression
        // size is found. Omit to use the existing first-result policy.
        std::optional< uint32_t > max_weighted_size;
        // Cooperative wall-clock limit for solver work, in milliseconds.
        // A pass already in progress may finish after the deadline.
        std::optional< uint32_t > time_limit_ms;
    };

    Result< SimplifyOutcome > Simplify(
        const std::vector< uint64_t > &sig, const std::vector< std::string > &vars,
        const Expr *input_expr, const Options &opts
    );

} // namespace cobra
