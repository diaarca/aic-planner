#pragma once

#include "aic-planner/blueprint/blueprint_layout.hpp"
#include "aic-planner/production/production_network.hpp"

namespace aic
{
// Fixed Valley IV plant module: planter / picker / planter, with a pylon below.
inline constexpr int plant_module_width = 15;
inline constexpr int plant_module_height = 9;

struct PlantModule
{
    struct Member
    {
        int entity, x, y, rotation;
    };
    struct Belt
    {
        int source, destination, output, input;
        std::vector<std::pair<int, int>> path;
    };
    int width, height;
    std::vector<Member> members;
    std::vector<Belt> belts;
};

PlantModule make_plant_module(const FactoryNetwork &network, const FactoryEntity &picker, int pylon,
                              int stash, bool folded, int rotation);
void add_plant_transit_stock(const FactoryNetwork &network, BlueprintLayout &layout);
std::map<int, int> add_plant_pylons(FactoryNetwork &network, const Facility *pylon);
void fix_plant_paths(FactoryNetwork &network, const BlueprintLayout &layout, bool standalone);
} // namespace aic
