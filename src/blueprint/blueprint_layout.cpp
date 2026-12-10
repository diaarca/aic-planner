#include "aic-planner/blueprint/blueprint_layout.hpp"
#include <set>
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace aic
{
namespace
{
std::pair<int, int> rotate_direction(int x, int y, int rotation)
{
    switch (rotation)
    {
    case 0:
        return {x, y};
    case 90:
        return {y, -x};
    case 180:
        return {-x, -y};
    case 270:
        return {-y, x};
    default:
        throw std::invalid_argument("Rotation must be 0, 90, 180, or 270 degrees");
    }
}
} // namespace

std::pair<int, int> rotate_cell(int x, int y, int width, int height, int rotation)
{
    switch (rotation)
    {
    case 0:
        return {x, y};
    case 90:
        return {y, width - 1 - x};
    case 180:
        return {width - 1 - x, height - 1 - y};
    case 270:
        return {height - 1 - y, x};
    default:
        throw std::invalid_argument("Rotation must be 0, 90, 180, or 270 degrees");
    }
}

PlacedPort rotate_port(const PlacedPort &port, int width, int height, int rotation)
{
    auto result = port;
    const auto [x, y] = rotate_cell(port.x, port.y, width, height, rotation);
    const auto [fx, fy] = rotate_direction(port.fx, port.fy, rotation);
    result.x = x;
    result.y = y;
    result.fx = fx;
    result.fy = fy;
    return result;
}

PlacedBlueprintEntity rotate_entity(const PlacedBlueprintEntity &entity, int width, int height,
                                    int rotation)
{
    auto result = entity;
    const auto first = rotate_cell(entity.x, entity.y, width, height, rotation);
    const auto last = rotate_cell(entity.x + entity.width - 1, entity.y + entity.height - 1, width,
                                  height, rotation);
    result.x = std::min(first.first, last.first);
    result.y = std::min(first.second, last.second);
    if (rotation == 90 || rotation == 270)
        std::swap(result.width, result.height);
    result.rotation = (entity.rotation + rotation) % 360;
    for (auto &port : result.ports)
        port = rotate_port(port, width, height, rotation);
    return result;
}

int rotate_conveyor_mask(int mask, int rotation)
{
    if (rotation < 0 || rotation > 270 || rotation % 90 != 0)
        throw std::invalid_argument("Rotation must be 0, 90, 180, or 270 degrees");
    constexpr int directions[] = {CONV_NORTH, CONV_EAST, CONV_SOUTH, CONV_WEST};
    int result = 0;
    for (int index = 0; index < 4; ++index)
        if (mask & directions[index])
            result |= directions[(index + rotation / 90) % 4];
    return result;
}

size_t BlueprintLayout::belt_tiles() const
{
    size_t length = 0;
    for (const auto &path : conveyor_paths)
        length += path.size() - 2;
    return length;
}

bool BlueprintLayout::overlaps_depot_bus(const std::vector<DepotBusPiece> &bus,
                                        std::pair<int, int> origin) const
{
    if (bus.empty())
        return false;
    const auto [ox, oy] = origin;
    std::set<std::pair<int, int>> pipe_tiles, belt_tiles;
    for (size_t i = 0; i < conveyor_paths.size(); ++i)
    {
        const auto &path = conveyor_paths[i];
        if (path.size() < 3)
            continue;
        auto &tiles = i < path_phases.size() && path_phases[i] != MaterialPhase::Solid
                          ? pipe_tiles
                          : belt_tiles;
        tiles.insert(path.begin() + 1, path.end() - 1);
    }
    for (const auto &piece : bus)
    {
        for (const auto &entity : entities)
            if (ox + entity.x < piece.x + piece.width && piece.x < ox + entity.x + entity.width &&
                oy + entity.y < piece.y + piece.height && piece.y < oy + entity.y + entity.height)
                return true;
        for (int x = piece.x; x < piece.x + piece.width; ++x)
            for (int y = piece.y; y < piece.y + piece.height; ++y)
            {
                const auto cell = std::make_pair(x - ox, y - oy);
                if (belt_tiles.count(cell) || (conveyor_cells.count(cell) && !pipe_tiles.count(cell)))
                    return true;
            }
    }
    return false;
}

void BlueprintLayout::rotate(int rotation)
{
    if (rotation == 0)
        return;
    const auto turn = [&](std::pair<int, int> cell)
    { return rotate_cell(cell.first, cell.second, bounding_width, bounding_height, rotation); };

    for (auto &entity : entities)
        entity = rotate_entity(entity, bounding_width, bounding_height, rotation);
    decltype(conveyor_cells) rotated_cells;
    for (const auto &[cell, mask] : conveyor_cells)
        rotated_cells.emplace(turn(cell), rotate_conveyor_mask(mask, rotation));
    conveyor_cells = std::move(rotated_cells);
    decltype(conveyor_items) rotated_items;
    for (const auto &[cell, item] : conveyor_items)
        rotated_items.emplace(turn(cell), item);
    conveyor_items = std::move(rotated_items);
    for (auto &path : conveyor_paths)
        for (auto &cell : path)
            cell = turn(cell);
    for (auto *cells : {&conveyor_overpasses, &pipe_overpasses, &pipe_belt_crossings})
        for (auto &cell : *cells)
            cell = turn(cell);

    // Climate coordinates are absolute. Keep the same origin until the turned pose is bound.
    for (auto *rectangles : {&needed_climates, &emitted_climates})
        for (auto &rectangle : *rectangles)
        {
            const int x = rectangle.x - area_origin.first, y = rectangle.y - area_origin.second;
            const auto [x1, y1] = turn({x, y});
            const auto [x2, y2] = turn({x + rectangle.width - 1, y + rectangle.height - 1});
            rectangle.x = area_origin.first + std::min(x1, x2);
            rectangle.y = area_origin.second + std::min(y1, y2);
            if (rotation % 180)
                std::swap(rectangle.width, rectangle.height);
        }
    if (rotation % 180)
        std::swap(bounding_width, bounding_height);
    depot_bus.clear();
    blocked_tiles.clear();
    alternate_sites.clear();
}

void BlueprintLayout::bind_to_area(const Area &area, std::pair<int, int> origin)
{
    for (auto *rectangles : {&needed_climates, &emitted_climates})
        for (auto &rectangle : *rectangles)
        {
            rectangle.x += origin.first - area_origin.first;
            rectangle.y += origin.second - area_origin.second;
        }
    fixed_area = area.name;
    area_origin = origin;
    depot_bus = area.depot_bus;
    for (auto &piece : depot_bus)
    {
        piece.x -= origin.first;
        piece.y -= origin.second;
    }
}

std::pair<int, int> BlueprintLayout::normalize()
{
    if (entities.empty() && conveyor_cells.empty())
        return {0, 0};
    int min_x = std::numeric_limits<int>::max(), min_y = min_x;
    int max_x = std::numeric_limits<int>::min(), max_y = max_x;
    auto include = [&](int x, int y)
    {
        min_x = std::min(min_x, x);
        min_y = std::min(min_y, y);
        max_x = std::max(max_x, x);
        max_y = std::max(max_y, y);
    };
    for (const auto &entity : entities)
    {
        include(entity.x, entity.y);
        include(entity.x + entity.width - 1, entity.y + entity.height - 1);
    }
    for (const auto &[cell, mask] : conveyor_cells)
        include(cell.first, cell.second);
    for (auto &entity : entities)
    {
        entity.x -= min_x;
        entity.y -= min_y;
        for (auto &port : entity.ports)
        {
            port.x -= min_x;
            port.y -= min_y;
        }
    }
    for (auto &piece : depot_bus)
    {
        piece.x -= min_x;
        piece.y -= min_y;
    }
    decltype(conveyor_cells) shifted_cells;
    decltype(conveyor_items) shifted_items;
    for (const auto &[cell, mask] : conveyor_cells)
        shifted_cells[{cell.first - min_x, cell.second - min_y}] = mask;
    for (const auto &[cell, item] : conveyor_items)
        shifted_items[{cell.first - min_x, cell.second - min_y}] = item;
    conveyor_cells = std::move(shifted_cells);
    conveyor_items = std::move(shifted_items);
    for (auto &path : conveyor_paths)
        for (auto &[x, y] : path)
        {
            x -= min_x;
            y -= min_y;
        }
    for (auto *bridges : {&conveyor_overpasses, &pipe_overpasses, &pipe_belt_crossings})
        for (auto &[x, y] : *bridges)
        {
            x -= min_x;
            y -= min_y;
        }
    bounding_width = max_x - min_x + 1;
    bounding_height = max_y - min_y + 1;
    return {min_x, min_y};
}
} // namespace aic
