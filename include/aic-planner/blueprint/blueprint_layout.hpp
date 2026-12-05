#pragma once

#include "aic-planner/data/area.hpp"
#include "aic-planner/data/facility.hpp"
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace aic
{

struct PlacedPort
{
    int x = 0;
    int y = 0;
    bool is_input = false;
    int fx = 0;
    int fy = 0;
    TransportMedium type = TransportMedium::Solid;
    std::string item;
};

struct PlacedBlueprintEntity
{
    std::string type;
    std::string name;
    std::string code;
    std::string recipe_name;
    std::string seed_loop;
    std::string operating_mode;
    double utilization = 0;
    int color_code = 39;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int rotation = 0; // 0, 90, 180, 270
    bool is_unloader = false;
    std::string mineral;
    std::vector<PlacedPort> ports;
};

enum ConveyorDir
{
    CONV_NORTH = 1,
    CONV_SOUTH = 2,
    CONV_EAST = 4,
    CONV_WEST = 8
};

struct ClimateRectangle
{
    int environment;
    int x, y, width, height; // Area coordinates.
};

struct BlueprintSite
{
    std::pair<int, int> origin;
    bool half_turn;
};

struct BlueprintLayout
{
    std::string product_name;
    double output_per_minute = 0;
    std::vector<std::string> startup_items;
    std::map<std::string, int> startup_stock;
    std::map<std::string, double> coproducts_per_minute;
    int bounding_width = 0;
    int bounding_height = 0;
    int depot_length = 0;
    std::vector<PlacedBlueprintEntity> entities;
    std::map<std::pair<int, int>, int> conveyor_cells; // (x, y) -> bitmask of ConveyorDir
    std::map<std::pair<int, int>, std::string> conveyor_items;
    // Ordered routes, including the source and destination port tiles.
    std::vector<std::vector<std::pair<int, int>>> conveyor_paths;
    std::vector<MaterialPhase> path_phases;
    std::string fixed_area;
    std::pair<int, int> area_origin;
    std::vector<BlueprintSite> alternate_sites;
    // Shared ground facilities in the layout's coordinate frame.
    std::vector<DepotBusPiece> depot_bus;
    std::vector<std::pair<int, int>> blocked_tiles;
    std::vector<ClimateRectangle> needed_climates, emitted_climates;
    std::vector<std::pair<int, int>> conveyor_overpasses;
    std::vector<std::pair<int, int>> pipe_overpasses;
    std::vector<std::pair<int, int>> pipe_belt_crossings;
    bool is_conveyor_feasible = false;

    size_t belt_tiles() const;
    bool overlaps_depot_bus(const std::vector<DepotBusPiece> &bus,
                            std::pair<int, int> origin) const;
    std::pair<int, int> normalize();
    void rotate_half_turn();
    void bind_to_area(const Area &area, std::pair<int, int> origin);
    void print() const;
};

std::string get_facility_code(const std::string &type, int index);
std::string uppercase_facility_code(std::string code);
int get_facility_color(const std::string &type);
int get_item_color(const std::string &item);

// Clockwise rotation in the planner's y-up tile coordinates.
std::pair<int, int> rotate_cell(int x, int y, int width, int height, int rotation);
PlacedPort rotate_port(const PlacedPort &port, int width, int height, int rotation);
PlacedBlueprintEntity rotate_entity(const PlacedBlueprintEntity &entity, int width, int height,
                                    int rotation);
int rotate_conveyor_mask(int mask, int rotation);

} // namespace aic
