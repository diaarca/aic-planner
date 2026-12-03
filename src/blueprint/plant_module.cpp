#include "aic-planner/blueprint/plant_module.hpp"
#include <algorithm>
#include <stdexcept>

namespace aic
{
PlantModule make_plant_module(const FactoryNetwork &network, const FactoryEntity &picker, int pylon,
                              int stash, bool folded, int rotation)
{
    const auto &planter = network.entities[picker.loop_partner];
    const int harvest = picker.loop_harvest;
    PlantModule module;
    if (harvest < 0)
    {
        module = {planter.base_w + picker.base_w + 4,
                  std::max(planter.base_h, picker.base_h) + 2,
                  {{planter.id, 0, 1, 180}, {picker.id, planter.base_w + 4, 1, 180}},
                  {}};
    }
    else if (folded)
    {
        module = {
            11,
            13,
            {{planter.id, 1, 1, 0}, {picker.id, 1, 7, 0}, {harvest, 6, 7, 180}, {pylon, 6, 2, 0}},
            {{planter.id, picker.id, 1, 1, {{2, 6}}},
             {picker.id, harvest, 4, 4, {{5, 12}, {6, 12}}},
             {picker.id, planter.id, 0, 0, {{1, 12}}}}};
        auto &return_path = module.belts.back().path;
        for (int y = 12; y >= 0; --y)
            return_path.emplace_back(0, y);
        return_path.emplace_back(1, 0);
        if (stash >= 0)
        {
            module.members.push_back({stash, 8, 3, 180});
            module.belts.push_back({harvest, stash, 1, 1, {{9, 6}}});
        }
    }
    else
    {
        module = {plant_module_width,
                  plant_module_height,
                  {{planter.id, 0, 3, 180},
                   {picker.id, 5, 3, 0},
                   {harvest, 10, 3, 180},
                   {pylon, 9, 0, 0}},
                  {{planter.id, picker.id, 0, 0, {{4, 2}, {5, 2}}},
                   {picker.id, harvest, 4, 4, {{9, 8}, {10, 8}}},
                   {picker.id, planter.id, 0, 0, {{5, 8}, {4, 8}}}}};
        if (stash >= 0)
        {
            module.members.push_back({stash, 6, 0, 270});
            module.belts.push_back({harvest, stash, 4, 2, {{10, 2}, {9, 2}}});
        }
    }

    for (auto &member : module.members)
    {
        const auto &entity = network.entities[member.entity];
        const bool sideways = member.rotation % 180 != 0;
        const int right = member.x + (sideways ? entity.base_h : entity.base_w) - 1;
        const int top = member.y + (sideways ? entity.base_w : entity.base_h) - 1;
        const auto first = rotate_cell(member.x, member.y, module.width, module.height, rotation);
        const auto last = rotate_cell(right, top, module.width, module.height, rotation);
        member.x = std::min(first.first, last.first);
        member.y = std::min(first.second, last.second);
        member.rotation = (member.rotation + rotation) % 360;
    }
    for (auto &belt : module.belts)
        for (auto &cell : belt.path)
            cell = rotate_cell(cell.first, cell.second, module.width, module.height, rotation);
    if (rotation % 180 != 0)
        std::swap(module.width, module.height);
    return module;
}

void add_plant_transit_stock(const FactoryNetwork &network, BlueprintLayout &layout)
{
    std::map<int, int> feedback_tiles;
    for (size_t i = 0; i < network.streams.size(); ++i)
    {
        const auto &stream = network.streams[i];
        const auto &source = network.entities[stream.src_entity];
        if (source.loop_harvest < 0 || stream.dst_entity != source.loop_partner)
            continue;
        if (source.loop_role == SeedLoopRole::Picker || source.loop_role == SeedLoopRole::Planter)
        {
            const int picker =
                source.loop_role == SeedLoopRole::Picker ? source.id : source.loop_partner;
            feedback_tiles[picker] += static_cast<int>(layout.conveyor_paths[i].size()) - 2;
        }
    }
    // Budget one more starter flower for each feedback tile beyond the straight module.
    for (const auto &[picker, tiles] : feedback_tiles)
        if (tiles > 4)
        {
            const auto &planter = network.entities[network.entities[picker].loop_partner];
            layout.startup_stock.at(planter.item_produced) += tiles - 4;
        }
}

std::map<int, int> add_plant_pylons(FactoryNetwork &network, const RecipeGraph &graph)
{
    auto &entities = network.entities;
    std::map<int, int> module_pylons;
    const size_t production_entities = entities.size();
    for (size_t index = 0; index < production_entities; ++index)
        if (entities[index].loop_role == SeedLoopRole::Picker && entities[index].loop_harvest >= 0)
        {
            auto check_banks = [](const FactoryEntity &entity)
            {
                if (entity.base_w != 5 || entity.base_h != 5 || entity.inputs.size() != 5 ||
                    entity.outputs.size() != 5)
                    throw std::invalid_argument(
                        "Plant template requires 5x5 machines with five solid ports on each bank");
                for (int port = 0; port < 5; ++port)
                {
                    const auto &in = entity.inputs[port];
                    const auto &out = entity.outputs[port];
                    if (in.x != port || in.y != 0 || in.fx != 0 || in.fy != -1 || out.x != port ||
                        out.y != 4 || out.fx != 0 || out.fy != 1)
                        throw std::invalid_argument(
                            "Plant template port geometry has changed; update the fixed layout");
                }
            };
            check_banks(entities[index]);
            check_banks(entities[entities[index].loop_partner]);
            check_banks(entities[entities[index].loop_harvest]);
            const auto &pylon = graph.facility("power_diffuser_1");
            if (pylon.width != 2 || pylon.height != 2)
                throw std::invalid_argument("Plant template requires a 2x2 electric pylon");
            FactoryEntity pole;
            pole.id = entities.size();
            pole.type = pylon.name;
            pole.name = pylon.name + "_" + std::to_string(module_pylons.size() + 1);
            pole.base_w = 2;
            pole.base_h = 2;
            pole.seed_loop = entities[index].seed_loop;
            pole.loop_role = SeedLoopRole::Pylon;
            pole.loop_partner = index;
            module_pylons[index] = pole.id;
            entities.push_back(pole);
        }
    return module_pylons;
}

void fix_plant_paths(FactoryNetwork &network, const BlueprintLayout &layout, bool standalone)
{
    const auto &entities = network.entities;
    for (auto &stream : network.streams)
    {
        stream.fixed_path.clear();
        const auto &source = entities[stream.src_entity];
        const auto &destination = entities[stream.dst_entity];
        if (source.loop_role == SeedLoopRole::Picker && source.loop_harvest >= 0)
        {
            const auto &left = layout.entities[source.loop_partner];
            const int x = left.x, y = left.y;
            stream.fixed_path =
                destination.loop_role == SeedLoopRole::Planter
                    ? std::vector<std::pair<int, int>>{{x + 5, y + 5}, {x + 4, y + 5}}
                    : std::vector<std::pair<int, int>>{{x + 9, y + 5}, {x + 10, y + 5}};
        }
        if (source.loop_role == SeedLoopRole::Planter && source.loop_harvest >= 0)
        {
            const auto &left = layout.entities[source.id];
            stream.fixed_path = {{left.x + 4, left.y - 1}, {left.x + 5, left.y - 1}};
        }
        if (standalone && source.loop_role == SeedLoopRole::Harvest)
        {
            const auto &right = layout.entities[source.id];
            stream.fixed_path = {{right.x, right.y - 1}, {right.x - 1, right.y - 1}};
        }
    }
}
} // namespace aic
