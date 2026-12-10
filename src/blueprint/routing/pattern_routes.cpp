#include "routing_internal.hpp"
#include <algorithm>
#include <array>

namespace aic::routing
{
std::vector<int> overloaded_cut(int width, int height, const std::vector<char> &open,
                                const std::vector<std::pair<Cell, Cell>> &endpoints)
{
    for (const bool vertical : {false, true})
    {
        const int length = vertical ? width : height;
        const int tracks = vertical ? height : width;
        const auto coordinate = [vertical](Cell cell)
        { return vertical ? cell.first : cell.second; };
        const auto index = [&](int depth, int track)
        { return vertical ? track * width + depth : depth * width + track; };
        std::vector<int> change(length);
        for (const auto &[a, b] : endpoints)
        {
            const int first = coordinate(a), second = coordinate(b);
            const int low = std::min(first, second), high = std::max(first, second);
            if (low < 0 || high >= length)
                return {};
            ++change[low];
            --change[high];
        }
        int demand = 0;
        for (int depth = 0; depth + 1 < length; ++depth)
        {
            demand += change[depth];
            if (demand <= 0)
                continue;
            int capacity = 0;
            for (int track = 0; track < tracks; ++track)
                capacity += open[index(depth, track)] && open[index(depth + 1, track)];
            if (capacity >= demand)
                continue;
            std::vector<int> conflicts;
            for (size_t s = 0; s < endpoints.size(); ++s)
                if ((coordinate(endpoints[s].first) <= depth) !=
                    (coordinate(endpoints[s].second) <= depth))
                    conflicts.push_back(static_cast<int>(s));
            return conflicts;
        }
    }
    return {};
}

std::vector<std::vector<Cell>> ground_patterns(Cell source, Cell target)
{
    std::vector<std::vector<Cell>> paths;
    const auto append = [&](const std::array<Cell, 3> &waypoints)
    {
        std::vector<Cell> path{source};
        auto [x, y] = source;
        for (const auto &[end_x, end_y] : waypoints)
            while (x != end_x || y != end_y)
            {
                x += (end_x > x) - (end_x < x);
                y += (end_y > y) - (end_y < y);
                path.emplace_back(x, y);
            }
        if (std::find(paths.begin(), paths.end(), path) == paths.end())
            paths.push_back(std::move(path));
    };
    const auto [x0, y0] = source;
    const auto [x1, y1] = target;
    for (int x : {x0, x1, x0 + (x1 - x0) / 2})
        append({Cell{x, y0}, Cell{x, y1}, target});
    for (int y : {y0, y1, y0 + (y1 - y0) / 2})
        append({Cell{x0, y}, Cell{x1, y}, target});
    return paths;
}
} // namespace aic::routing
