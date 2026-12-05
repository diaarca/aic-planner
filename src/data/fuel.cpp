#include "aic-planner/data/fuel.hpp"
#include "aic-planner/data/json_io.hpp"
#include <nlohmann/json.hpp>

namespace aic
{

std::vector<Fuel> Fuel::read_json(const std::string &filename)
{
    const auto j = read_json_file(filename);

    std::vector<Fuel> fuels;
    for (const auto &item : j)
    {
        fuels.emplace_back(item.value("fuel", ""), item.value("power", 0.0),
                           item.value("duration", 0.0));
    }
    return fuels;
}

} // namespace aic
