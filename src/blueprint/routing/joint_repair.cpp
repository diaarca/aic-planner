#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model_solver.h"
#include "routing_internal.hpp"

namespace aic::routing
{
std::optional<std::vector<int>>
select_joint_paths(const std::vector<std::vector<int>> &costs,
                   const std::vector<std::pair<int, int>> &conflicts, Clock::time_point deadline)
{
    using namespace operations_research::sat;
    CpModelBuilder builder;
    std::vector<BoolVar> choices;
    LinearExpr total;
    for (const auto &stream : costs)
    {
        std::vector<BoolVar> alternatives;
        for (const int cost : stream)
        {
            const auto selected = builder.NewBoolVar();
            total += cost * selected;
            choices.push_back(selected);
            alternatives.push_back(selected);
        }
        builder.AddExactlyOne(alternatives);
    }
    for (const auto &[a, b] : conflicts)
        builder.AddAtMostOne({choices[a], choices[b]});
    builder.Minimize(total);

    SatParameters parameters;
    parameters.set_num_workers(1);
    const auto remaining = std::chrono::duration<double>(deadline - Clock::now()).count();
    if (remaining <= 0)
        return std::nullopt;
    parameters.set_max_time_in_seconds(remaining);
    Model model;
    model.Add(NewSatParameters(parameters));
    const auto response = SolveCpModel(builder.Build(), &model);
    if (response.status() != CpSolverStatus::OPTIMAL &&
        response.status() != CpSolverStatus::FEASIBLE)
        return std::nullopt;

    std::vector<int> selection;
    size_t index = 0;
    for (const auto &stream : costs)
        for (size_t p = 0; p < stream.size(); ++p)
            if (SolutionBooleanValue(response, choices[index++]))
                selection.push_back(static_cast<int>(p));
    return selection;
}
} // namespace aic::routing
