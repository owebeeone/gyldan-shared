#include "transaction_fresh.h"

int main(int argc, char **argv) {
    p::Space::windows = true;
    try {
        using Map = p::MeasuredMapping;
        constexpr auto budget = 96ULL * 1024 * 1024;
        Map::limit_bytes = budget;
        if (argc == 1) {
            {
                p::DirectUnit unit(mapped::SegmentSize::standard());
                auto n = mapped::SegmentNumber::at(2);
                unit.space.provision(n);
                const auto before = Map::live;
                Map::limit_bytes = before + b::NumberAccess::raw(unit.config.capacity.bytes()) - 1;
                try {
                    static_cast<void>(unit.space.view(n));
                    throw std::runtime_error("cold attachment ignored cap");
                } catch (const p::MappingLimit &) {
                    require(Map::live == before &&
                                unit.space.state(n) == mapped::MappingState::not_mapped,
                            "refused attachment leaked");
                }
                ++Map::limit_bytes;
                require(unit.space.view(n).is_known() && Map::live == Map::limit_bytes,
                        "exact admission failed");
                Map::limit_bytes = budget;
            }
            require(Map::live == 0, "mapping charge leaked");
            exercise<p::DirectUnit>(128, true);
        } else if (run_fresh<p::DirectUnit>(argc, argv) != 0) {
            return 1;
        }
        require(Map::live == 0 && !Map::Charge::head, "unit retained mappings");
        std::cout << "mapped_bytes=" << Map::peak << " evictions=" << p::Space::evictions
                  << " sampled_mappings=" << p::Space::high_water << '\n';
        require(p::Space::evictions > 0, "window did not evict");
        return 0;
    } catch (const p::Difference &) {
        std::cerr << "physical divergence\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
