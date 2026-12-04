#pragma once

#include "aic-planner/data/mineral.hpp"
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace aic
{

struct Product
{
    std::string name;
    double value = 0;
    std::map<std::string, double> mineral_consumption;
    double production_time = 0;

    double factory_width = 0;
    double factory_height = 0;
    double factory_depot = 0;
    std::map<std::string, double> factory_facilities;
    std::string candidate_area;
    bool rebuilding = false;
    std::map<std::string, double> depot_plant_rates; // Items per minute per factory copy.
    std::map<std::string, double> depot_intermediate_rates;
    bool internal_supply_only = false;
    std::map<std::string, double> coproduct_per_unit;
    int recipe_variant = 0;

    std::string layout_key() const
    {
        auto target = rebuilding ? "rebuilding/" + name : name;
        if (recipe_variant > 0)
            target += "-recipe-" + std::to_string(recipe_variant + 1);
        return candidate_area.empty() ? target : candidate_area + "/" + target;
    }

    static std::vector<Product> read_json(const std::string &filename);

    friend std::ostream &operator<<(std::ostream &os, const Product &p);
    static void print_table(const std::vector<Product> &products);
};

} // namespace aic
