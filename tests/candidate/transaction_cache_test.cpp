#include "transaction_fresh.h"

namespace {
void retry_limits() {
    using Map = p::MeasuredMapping;
    const auto budget = Map::limit_bytes;
    p::DirectUnit unit(mapped::SegmentSize::standard());
    const auto second = mapped::SegmentNumber::at(2);
    const auto third = second.next();
    unit.space.provision(third);
    static_cast<void>(unit.space.view(second));
    Map::limit_bytes = Map::live;
    unsigned calls = 0;
    const auto lookup = [&] {
        ++calls;
        return unit.space.view(third).is_known();
    };
    require(point_read(unit.space, lookup) && calls == 2 && Map::live == Map::limit_bytes,
            "cold read did not reclaim the inactive mapping");
    unit.space.trim();
    --Map::limit_bytes;
    calls = 0;
    try {
        static_cast<void>(point_read(unit.space, lookup));
        throw std::runtime_error("cold read exceeded mapping allowance");
    } catch (const p::MappingLimit &) {
        require(calls == 2 && unit.space.state(third) == mapped::MappingState::not_mapped,
                "retry did not stop at the cold limit");
    }
    Map::limit_bytes = budget;
}
} // namespace

int main(int argc, char **argv) {
    using Map = p::MeasuredMapping;
    Map::limit_bytes = 96ULL * 1024 * 1024;
    p::Space::windows = true;
    p::Space::hot = 9;
    p::Space::close_files = argc == 1;
    p::Space::activate_cold = argc == 1;
    try {
        unsigned rows = 128;
        if (argc == 1) {
            retry_limits();
        }
        if (argc > 1) {
            const std::string_view mode(argv[1]);
            require(mode == "cache" || mode == "double" || mode == "handles" ||
                        mode == "activate" || mode == "compact",
                    "choose cache, double, handles, activate or compact");
            if (mode == "compact") {
                p::Space::capacity_hint = mapped::SegmentSize::of(b::ByteCount::mebibytes(1));
                p::Space::hot *= 4;
                p::Space::retain *= 4;
            }
            p::Space::activate_cold = mode == "activate" || mode == "compact";
            p::Space::close_files = mode == "handles" || p::Space::activate_cold;
            rows = mode == "cache" ? 1024U : 2048U;
        }
        exercise<p::DirectUnit>(rows, true);
        require(Map::live == 0 && !Map::Charge::head, "unit retained mappings");
        std::cout << "mapped_bytes=" << Map::peak << " evictions=" << p::Space::evictions
                  << " read_retries=" << p::Space::read_retries
                  << " sampled_mappings=" << p::Space::high_water << '\n';
        require(p::Space::evictions > 0, "window did not evict");
        return 0;
    } catch (const p::Difference &) {
        std::cerr << "physical divergence\n";
    } catch (const p::MappingLimit &) {
        std::cerr << "mapping refusal in " << Map::phase << " row=" << Map::row
                  << " before=" << Map::start << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
