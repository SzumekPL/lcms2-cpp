#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break lcms.hpp
#endif
#include <lcms.hpp>

#include <cstdint>
#include <vector>

int main()
{
    const auto srgb = lcms::Profile::sRgb();
    const auto lab = lcms::Profile::lab();
    if (!srgb || !lab)
        return 1;
    const auto toLab = lcms::Transform<lcms::Rgb8, lcms::LabD>::create(*srgb, *lab);
    if (!toLab)
        return 1;
    const auto white = toLab->apply(std::vector<std::uint8_t>{255, 255, 255});
    return white && white->size() == 3 && (*white)[0] > 99.9 && (*white)[0] < 100.1 ? 0 : 1;
}
