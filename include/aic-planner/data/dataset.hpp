#pragma once
#include "aic-planner/data/area.hpp"
#include "aic-planner/data/facility.hpp"
#include "aic-planner/data/fuel.hpp"
#include "aic-planner/data/product.hpp"
#include "aic-planner/data/region.hpp"
#include <filesystem>

namespace aic
{
struct Dataset
{
    Region region;
    bool automatic_recipes = false;
    std::vector<Product> products;
    std::vector<Area> areas;
    std::vector<Fuel> fuels;
    std::vector<Facility> facilities;
    static Dataset load(const std::filesystem::path &folder);
};
} // namespace aic
