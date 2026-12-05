#include "aic-planner/data/product.hpp"
#include "aic-planner/data/json_io.hpp"
#include <nlohmann/json.hpp>

namespace aic
{

std::vector<Product> Product::read_json(const std::string &filename)
{
    const auto j = read_json_file(filename);

    std::vector<Product> products;
    for (const auto &item : j)
    {
        Product prod;
        prod.name = item.value("product", "");
        prod.value = item.value("value", 0.0);
        products.push_back(prod);
    }
    return products;
}

} // namespace aic
