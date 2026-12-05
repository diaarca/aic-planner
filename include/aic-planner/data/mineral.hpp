#pragma once

#include <string>

namespace aic
{

struct Mineral
{
    std::string name;
    double limit;

    Mineral() = default;
    Mineral(std::string n, double l) : name(n), limit(l) {}
};

} // namespace aic
