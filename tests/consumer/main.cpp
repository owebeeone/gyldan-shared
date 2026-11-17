#include <gyldan/shared/shared.h>
bool other();
int main() {
    auto control = std::make_shared<gyldan::shared::SessionControl<>>(gyldan::shared::Access::read_only);
    control->check_new_handle();
    return other() && gyldan::shared::segment_size({}) == gyldan::generations::SegmentSize::standard() ? 0 : 1;
}
