#undef NDEBUG // keep asserts in Release builds
#include <lcms.hpp>
#include <lcms2_plugin.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#ifdef __linux__
#include <csignal>
#include <sys/resource.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

// The wrapper must behave exactly like the C API, above all on bad input: the same profiles open, the same transforms
// can be made, with the same messages, and every byte of the output is the same.
// Deliberate differences (fixes):
//  1. C reports some damage only to the log callback and goes on without the damaged part, so the colors are silently
//     wrong. In the wrapper everything that C reports is an error.
//  2. Alpha is copied when both formats have it (C: only with cmsFLAGS_COPY_ALPHA, else it stays as it was), and
//     apply() makes it opaque when only the output has it.
//  3. Buffers that do not hold the same whole number of pixels, or overlap so that C would write over pixels before it
//     reads them, are std::errc::invalid_argument, and nothing is written. C has no way to know and reads and writes
//     out of bounds; the test never makes those calls.
//  4. White points, primaries and gammas that make no sense are std::errc::invalid_argument. C gives NULL without a
//     reason, or a profile full of NaN.
//  5. A profile over 512 MB is std::errc::file_too_large. C cuts the size to 32 bits.
//  6. Bytes over 0x7F in a name of the old kind, which should be ASCII, are Latin-1. C makes other letters of them, on Linux
//     even text that is not UTF-8.
//  7. toMemory() and toFile() of an opened profile give the bytes that it was opened from. C writes the parts that were
//     used in the meantime again, with rounding, and sometimes cannot.
//  8. What C reports while it converts is an error of apply() and applyInto(), after the output was written.
//  9. A moved-from object gives std::errc::invalid_argument. C crashes on NULL.

namespace {

namespace fs = std::filesystem;
using namespace lcms;

int opened = 0, transformed = 0, errors = 0;

// ---- Raw C ----

struct Message {
    cmsUInt32Number code;
    std::string text;
};

// A context whose messages go to the vector given as its user data.
struct C {
    std::vector<Message> log;
    cmsContext context = cmsCreateContext(nullptr, &log);

    C()
    {
        assert(context);
        cmsSetLogErrorHandlerTHR(context, [](cmsContext c, cmsUInt32Number code, const char* text) {
            static_cast<std::vector<Message>*>(cmsGetContextUserData(c))->push_back({code, text});
        });
    }
    C(const C&) = delete;
    C& operator=(const C&) = delete;
    ~C() { cmsDeleteContext(context); }

    cmsHPROFILE open(const Bytes& b)
    {
        return cmsOpenProfileFromMemTHR(context, b.data(), static_cast<cmsUInt32Number>(b.size()));
    }
};

Bytes cSave(cmsHPROFILE p)
{
    cmsUInt32Number size = 0;
    assert(cmsSaveProfileToMem(p, nullptr, &size) && size > 0);
    Bytes b(size);
    assert(cmsSaveProfileToMem(p, b.data(), &size));
    return b;
}

// Takes the profile.
Bytes cBytes(cmsHPROFILE p)
{
    assert(p);
    const Bytes b = cSave(p);
    cmsCloseProfile(p);
    return b;
}

// ---- Inputs ----

std::uint32_t next(std::uint32_t& seed) { return seed = seed * 1664525 + 1013904223; }

template <class T>
std::vector<T> noise(std::size_t n, std::uint32_t seed)
{
    std::vector<T> v(n);
    for (T& x : v) {
        const std::uint32_t r = next(seed) >> 8;
        if constexpr (std::is_floating_point_v<T>) {
            const T special[] = {0, 1, -1, 2, 100, -T(1e30), T(1e30), std::numeric_limits<T>::quiet_NaN(),
                                 std::numeric_limits<T>::infinity(), -std::numeric_limits<T>::infinity()};
            x = r % 16 < std::size(special) ? special[r % 16] : static_cast<T>(r % 10007) / T(10006) * (r % 2 ? T(1) : T(100));
        } else {
            x = r % 8 == 0 ? T(0) : r % 8 == 1 ? (std::numeric_limits<T>::max)() : static_cast<T>(r);
        }
    }
    return v;
}

Bytes readAll(const fs::path& path)
{
    std::ifstream f(path, std::ios::binary);
    assert(f);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

Bytes testbed(const char* name) { return readAll(fs::path(LCMS_TESTBED) / name); }

Bytes head(const Bytes& b, std::size_t n) { return Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n)); }

void put32(Bytes& b, std::size_t at, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (24 - 8 * i));
}

// The date of creation, so that profiles made in two different seconds compare equal.
Bytes undated(Bytes b)
{
    assert(b.size() >= 128);
    std::fill(b.begin() + 24, b.begin() + 36, std::uint8_t{0});
    return b;
}

template <class T>
bool sameBytes(const std::vector<T>& a, const std::vector<T>& b) // also NaN
{
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
}

// ---- Comparisons ----

void sameError(const Error& e, const std::vector<Message>& log)
{
    ++errors;
    assert(e.code.category() == category());
    if (log.empty()) {
        assert(e.code == errc::undefined && e.message == e.code.message());
        return;
    }
    std::string all;
    for (const Message& m : log)
        all += (all.empty() ? "" : "; ") + m.text;
    assert(e.code.value() == static_cast<int>(log.front().code) && e.message == all.substr(0, 1023));
    assert(e.code.message() != "unknown error");
}

void invalid(const Error& e, std::string_view text = "")
{
    ++errors;
    assert(e.code == std::errc::invalid_argument && !e.message.empty());
    assert(text.empty() || e.message == text);
}

bool isUtf8(std::string_view s)
{
    for (std::size_t i = 0; i < s.size();) {
        const auto lead = static_cast<unsigned char>(s[i]);
        const std::size_t size = lead < 0x80 ? 1 : lead < 0xC2 ? 0 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : lead < 0xF5 ? 4 : 0;
        if (size == 0 || i + size > s.size())
            return false;
        for (std::size_t k = 1; k < size; ++k)
            if ((s[i + k] & 0xC0) != 0x80)
                return false;
        i += size;
    }
    return true;
}

// The same facts, and the same bytes when saved: those of `file`, or for a built-in profile those of C.
// C has the profile `p` open, with its messages in c.log.
void sameProfile(const Profile& w, C& c, cmsHPROFILE p, const Bytes* file)
{
    assert(static_cast<unsigned>(w.colorSpace()) == static_cast<unsigned>(cmsGetColorSpace(p)));
    assert(static_cast<unsigned>(w.profileClass()) == static_cast<unsigned>(cmsGetDeviceClass(p)));
    assert(w.version() == cmsGetProfileVersion(p));

    (void)Profile::fromMemory({}); // an older message must not come back
    c.log.clear();
    char text[2000], kind[4] = {}; // of the name: "mluc" is Unicode, the older ones are ASCII
    cmsReadRawTag(p, cmsIsTag(p, cmsSigProfileDescriptionMLTag) ? cmsSigProfileDescriptionMLTag : cmsSigProfileDescriptionTag,
                  kind, sizeof kind);
    const cmsUInt32Number size = cmsGetProfileInfoUTF8(p, cmsInfoDescription, "en", "US", text, sizeof text);
    const auto description = w.description();
    if (size > 0) {
        const std::string expected(text, size - 1);
        const bool strange = expected.find("\xEF\xBE") + 1 || expected.find("\xEF\xBF") + 1 || expected.find("\xF7") + 1;
        assert(description && isUtf8(*description));
        if (strange && std::memcmp(kind, "mluc", 4) != 0)
            assert(*description != expected); // difference 6
        else
            assert(*description == expected);
    } else if (description) { // it has none, or one without a letter
        assert(description->empty() && c.log.empty());
        assert(!cmsIsTag(p, cmsSigProfileDescriptionTag) || cmsReadTag(p, cmsSigProfileDescriptionTag));
    } else {
        sameError(description.error(), c.log);
    }

    const auto saved = w.toMemory();
    assert(saved && (file ? *saved == *file : undated(*saved) == undated(cSave(p)))); // difference 7
}

// Whether it opens.
bool sameOpen(const Bytes& b)
{
    ++opened;
    C c;
    const cmsHPROFILE p = c.open(b);
    const auto w = Profile::fromMemory(b);
    assert(w.has_value() == (p && c.log.empty())); // difference 1
    if (w)
        sameProfile(*w, c, p, &b);
    else
        sameError(w.error(), c.log);
    if (p)
        cmsCloseProfile(p);
    return w.has_value();
}

// Whether the transform can be made. Both profiles must open.
template <class In, class Out>
bool sameTransform(const Bytes& from, const Bytes& to, int intent, bool compensate, std::size_t pixels = 40)
{
    ++transformed;
    using I = typename In::Element;
    using O = typename Out::Element;
    C c;
    const cmsHPROFILE cFrom = c.open(from), cTo = c.open(to);
    assert(cFrom && cTo && c.log.empty());
    const cmsHTRANSFORM t = cmsCreateTransformTHR(
        c.context, cFrom, In::code, cTo, Out::code, static_cast<cmsUInt32Number>(intent),
        (compensate ? cmsUInt32Number{cmsFLAGS_BLACKPOINTCOMPENSATION} : 0) |
            (In::alpha && Out::alpha ? cmsUInt32Number{cmsFLAGS_COPY_ALPHA} : 0)); // difference 2

    const auto w = [&] { // the profiles are gone before the transform is used
        const Profile wFrom = orThrow(Profile::fromMemory(from)), wTo = orThrow(Profile::fromMemory(to));
        return Transform<In, Out>::create(wFrom, wTo, static_cast<Intent>(intent),
                                          compensate ? BlackPoint::Compensate : BlackPoint::Keep);
    }();
    assert(w.has_value() == (t && c.log.empty())); // difference 1
    if (w) {
        const auto in = noise<I>(pixels * In::size, static_cast<std::uint32_t>(intent) + 7);
        std::vector<O> expected(pixels * Out::size, std::is_floating_point_v<O> ? O(1) : (std::numeric_limits<O>::max)());
        cmsDoTransform(t, in.data(), expected.data(), static_cast<cmsUInt32Number>(pixels));
        const auto out = w->apply(in);
        assert(out && sameBytes(*out, expected));

        std::vector<O> mine(pixels * Out::size, O(3)), theirs = mine;
        cmsDoTransform(t, in.data(), theirs.data(), static_cast<cmsUInt32Number>(pixels));
        assert(w->applyInto(in, mine) && sameBytes(mine, theirs));
    } else {
        sameError(w.error(), c.log);
    }
    if (t)
        cmsDeleteTransform(t);
    cmsCloseProfile(cFrom);
    cmsCloseProfile(cTo);
    return w.has_value();
}

template <class... F>
struct Formats {};

// The profile of one side with every format of its color space, to and from sRGB in 8 bits and float.
template <class... F>
void everyFormat(const Bytes& profile, const Bytes& srgb, Formats<F...>)
{
    for (const int intent : {0, 1, 2, 3}) {
        const bool compensate = intent < 2;
        const bool ok[] = {(sameTransform<F, Rgb8>(profile, srgb, intent, compensate) &&
                            sameTransform<Rgb8, F>(srgb, profile, intent, !compensate) &&
                            sameTransform<RgbaF, F>(srgb, profile, intent, compensate) &&
                            sameTransform<F, Rgba16>(profile, srgb, intent, !compensate))...};
        assert(std::all_of(std::begin(ok), std::end(ok), [](bool b) { return b; }));
    }
}

using Argb8 = Format<std::uint8_t, TYPE_ARGB_8>;
using GrayFormats = Formats<Gray8, GrayA8, Gray16, GrayA16, GrayF>;
using RgbFormats = Formats<Rgb8, Bgr8, Rgba8, Bgra8, Rgb16, Rgba16, RgbF, RgbaF, Argb8>;
using CmykFormats = Formats<Cmyk8, Cmyk16, CmykF, Format<std::uint8_t, TYPE_KYMC_8>>;
using Lab8 = Format<std::uint8_t, TYPE_Lab_8>;
using LabFormats = Formats<LabF, LabD, Format<std::uint16_t, TYPE_Lab_16>, Lab8>;
using XyzFormats = Formats<XyzF, XyzD, Format<std::uint16_t, TYPE_XYZ_16>>;

// Every format of `F...` with a profile of another color space, on both sides.
template <class... F>
void wrongFormat(const Bytes& profile, const Bytes& srgb, Formats<F...>)
{
    const bool ok[] = {(sameTransform<F, Rgb8>(profile, srgb, 0, false) || sameTransform<Rgb8, F>(srgb, profile, 0, false))...};
    assert(std::none_of(std::begin(ok), std::end(ok), [](bool b) { return b; }));
}

// What does not compile: another type of element, no colors, planes, two extra elements, premultiplied without alpha
// (C reads past the buffer there), too many channels.
static_assert(isFormat<std::uint8_t, TYPE_RGB_8> && isFormat<double, TYPE_Lab_DBL> && isFormat<std::uint8_t, TYPE_RGBA_8_PREMUL>);
static_assert(!isFormat<std::int8_t, TYPE_RGB_8> && !isFormat<bool, TYPE_RGB_8> && !isFormat<std::uint16_t, TYPE_RGB_8>);
static_assert(!isFormat<float, TYPE_RGB_DBL> && !isFormat<std::uint64_t, TYPE_RGB_DBL> && !isFormat<std::uint32_t, TYPE_RGB_FLT>);
static_assert(!isFormat<std::uint16_t, TYPE_RGB_HALF_FLT> && !isFormat<float, TYPE_RGB_HALF_FLT> && !isFormat<std::uint8_t, 0>);
static_assert(sizeof(long double) == 8 || !isFormat<long double, TYPE_RGB_DBL>);
static_assert(!isFormat<std::uint8_t, BYTES_SH(1) | COLORSPACE_SH(PT_RGB)> && !isFormat<std::uint8_t, TYPE_RGB_8_PLANAR>);
static_assert(!isFormat<std::uint8_t, TYPE_RGB_8 | EXTRA_SH(2)> && !isFormat<std::uint16_t, TYPE_RGB_16 | PREMUL_SH(1)>);
static_assert(!isFormat<std::uint8_t, BYTES_SH(1) | CHANNELS_SH(15) | EXTRA_SH(1)>);

// ---- Tests ----

const Chromaticity kD65{0.3127, 0.3290};
const Primaries kRec709{{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}};

void testBuiltIn()
{
    const auto same = [](Result<Profile> w, ColorSpace space, ProfileClass profileClass, cmsHPROFILE (*make)(cmsContext)) {
        C c;
        const cmsHPROFILE p = make(c.context);
        assert(w && p && w->colorSpace() == space && w->profileClass() == profileClass);
        sameProfile(*w, c, p, nullptr);
        assert(sameOpen(cSave(p)));
        cmsCloseProfile(p);
    };
    same(Profile::sRgb(), ColorSpace::Rgb, ProfileClass::Display, cmsCreate_sRGBProfileTHR);
    same(Profile::xyz(), ColorSpace::Xyz, ProfileClass::Abstract, cmsCreateXYZProfileTHR);
    same(Profile::lab(), ColorSpace::Lab, ProfileClass::Abstract,
         [](cmsContext c) { return cmsCreateLab4ProfileTHR(c, nullptr); });
    same(Profile::gray(2.2), ColorSpace::Gray, ProfileClass::Display, [](cmsContext c) {
        cmsToneCurve* const g = cmsBuildGamma(c, 2.2);
        const cmsHPROFILE p = cmsCreateGrayProfileTHR(c, cmsD50_xyY(), g);
        cmsFreeToneCurve(g);
        return p;
    });
    same(Profile::rgb(kD65, kRec709, 1.8), ColorSpace::Rgb, ProfileClass::Display, [](cmsContext c) {
        const cmsCIExyY white{0.3127, 0.3290, 1};
        const cmsCIExyYTRIPLE primaries{{0.64, 0.33, 1}, {0.30, 0.60, 1}, {0.15, 0.06, 1}};
        cmsToneCurve* const g = cmsBuildGamma(c, 1.8);
        cmsToneCurve* const three[] = {g, g, g};
        const cmsHPROFILE p = cmsCreateRGBProfileTHR(c, &white, &primaries, three);
        cmsFreeToneCurve(g);
        return p;
    });
    assert(Profile::sRgb()->description().value() == "sRGB built-in" && Profile::sRgb()->version() == 4.4);

    // Difference 4.
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    for (const double gamma : {nan, inf, -inf, -1.0, 0.0, 32768.0, 1e300}) {
        invalid(Profile::gray(gamma).error());
        invalid(Profile::rgb(kD65, kRec709, gamma).error());
    }
    for (const double gamma : {0.01, 1.0, 32767.0})
        assert(Profile::gray(gamma) && Profile::rgb(kD65, kRec709, gamma));
    for (const Chromaticity white : {Chromaticity{nan, 0.3}, {0.3, nan}, {inf, 0.3}, {0.3, inf}, {0.3, 0}, {0, 0}, {0.3, 1e-320}})
        invalid(Profile::rgb(white, kRec709, 2.2).error(), "no color space has such a white and primaries");
    for (const Chromaticity bad : {Chromaticity{nan, 0.3}, {0.3, inf}, {0.3, 0.6}}) // {0.3, 0.6}: green twice
        invalid(Profile::rgb(kD65, {bad, kRec709.green, kRec709.blue}, 2.2).error());
    invalid(Profile::rgb(kD65, {{0.1, 0.1}, {0.2, 0.2}, {0.3, 0.3}}, 2.2).error());
    assert(Profile::rgb({0.32168, 0.33767}, {{0.7347, 0.2653}, {0, 1}, {0.0001, -0.077}}, 1)); // ACES: a negative y is fine
}

void testFormats(const Bytes& srgb)
{
    const Bytes gray = orThrow(orThrow(Profile::gray(2.2)).toMemory()), lab = orThrow(orThrow(Profile::lab()).toMemory()),
                xyz = orThrow(orThrow(Profile::xyz()).toMemory());
    const Bytes cmyk = testbed("test1.icc");
    everyFormat(gray, srgb, GrayFormats());
    everyFormat(srgb, srgb, RgbFormats());
    everyFormat(testbed("test5.icc"), srgb, RgbFormats());
    everyFormat(testbed("test4.icc"), srgb, Formats<Rgb8, RgbF>());
    everyFormat(cmyk, srgb, CmykFormats());
    for (const int intent : {0, 1, 2, 3}) // with the other half of the compensation
        assert((sameTransform<CmykF, RgbF>(cmyk, srgb, intent, intent >= 2)) &&
               (sameTransform<RgbF, CmykF>(srgb, cmyk, intent, intent < 2)));
    everyFormat(lab, srgb, LabFormats());
    everyFormat(xyz, srgb, XyzFormats());

    // Another color space than the format says.
    wrongFormat(gray, srgb, RgbFormats());
    wrongFormat(srgb, srgb, GrayFormats());
    wrongFormat(srgb, srgb, CmykFormats());
    wrongFormat(srgb, srgb, LabFormats());
    wrongFormat(cmyk, srgb, RgbFormats());
    wrongFormat(lab, srgb, XyzFormats());
    wrongFormat(xyz, srgb, LabFormats());
    const auto e = Transform<Cmyk8, Rgb8>::create(*Profile::sRgb(), *Profile::sRgb()).error();
    assert(e.code == errc::colorspace_check && e.message == "Wrong input color space on transform");
    assert((Transform<Rgb8, Lab8>::create(*Profile::sRgb(), *Profile::sRgb()).error().code == errc::colorspace_check));

    // Formats of C that work with integers on the other side, but not with floats.
    using Premultiplied = Format<std::uint8_t, TYPE_RGBA_8_PREMUL>;
    using Swapped = Format<std::uint16_t, TYPE_RGB_16_SE>;
    assert((sameTransform<Premultiplied, Rgba16>(srgb, srgb, 0, false)) && (sameTransform<Cmyk8, Premultiplied>(cmyk, srgb, 1, true)));
    assert((sameTransform<Swapped, Rgb8>(srgb, srgb, 0, false)) && (sameTransform<Cmyk8, Swapped>(cmyk, srgb, 1, true)));
    assert(!(sameTransform<RgbaF, Premultiplied>(srgb, srgb, 0, false)) && !(sameTransform<Swapped, RgbF>(srgb, srgb, 0, false)));

    // Formats that Little CMS has no code for, and intents that do not exist (10 to 15 are its own, for CMYK).
    assert(!(sameTransform<Format<std::uint32_t, COLORSPACE_SH(PT_RGB) | CHANNELS_SH(3) | BYTES_SH(4)>, Rgb8>(srgb, srgb, 0, false)));
    for (const int intent : {-1, 4, 9, 10, 11, 12, 13, 14, 15, 16, 99, 1 << 30}) {
        const bool known = intent >= 10 && intent <= 15;
        assert((sameTransform<Rgb8, Rgb8>(srgb, srgb, intent, true)) == known);
        assert((sameTransform<Cmyk8, Cmyk8>(cmyk, testbed("test2.icc"), intent, false, 5)) == known);
    }
}

void testClasses(const Bytes& srgb)
{
    const Bytes lab = orThrow(orThrow(Profile::lab()).toMemory());
    C c;
    cmsToneCurve* const g = cmsBuildGamma(c.context, 2.0);
    cmsToneCurve* const three[] = {g, g, g};
    const Bytes link = cBytes(cmsCreateLinearizationDeviceLinkTHR(c.context, cmsSigRgbData, three));
    cmsFreeToneCurve(g);
    assert(sameOpen(link) && sameOpen(testbed("crayons.icc")) && sameOpen(testbed("ibm-t61.icc")) && sameOpen(testbed("test3.icc")));
    assert(!sameOpen(testbed("bad.icc")) && !sameOpen(testbed("toosmall.icc")));
    assert(sameOpen(testbed("bad_mpe.icc")));
    int good = 0, bad = 0;
    const std::vector<Bytes> all = {srgb, lab, link, testbed("test1.icc"), testbed("test4.icc"), testbed("bad_mpe.icc")};
    for (const Bytes& from : all)
        for (const Bytes& to : all)
            for (const int intent : {0, 3}) {
                ++(sameTransform<Rgb8, Rgb8>(from, to, intent, true, 5) ? good : bad);
                ++(sameTransform<RgbF, LabF>(from, to, intent, false, 5) ? good : bad);
                ++(sameTransform<Cmyk16, LabD>(from, to, intent, false, 5) ? good : bad);
            }
    assert(good >= 10 && bad >= 100);

    // The class, the color space and the PCS of a good profile replaced by every other, and by nonsense.
    for (const Bytes& base : {srgb, lab, link}) {
        for (const std::uint32_t profileClass :
             {std::uint32_t(cmsSigInputClass), std::uint32_t(cmsSigDisplayClass), std::uint32_t(cmsSigOutputClass),
              std::uint32_t(cmsSigLinkClass), std::uint32_t(cmsSigAbstractClass), std::uint32_t(cmsSigColorSpaceClass),
              std::uint32_t(cmsSigNamedColorClass), std::uint32_t(cmsSigColorEncodingSpaceClass), 0u, 0x78787878u, ~0u}) {
            Bytes b = base;
            put32(b, 12, profileClass);
            const bool opens = sameOpen(b);
            assert(opens == (profileClass != 0x78787878u && profileClass != ~0u));
            for (int intent = 0; opens && intent < 4; ++intent) {
                sameTransform<Rgb8, RgbF>(b, srgb, intent, true, 5);
                sameTransform<LabF, Rgb8>(b, srgb, intent, true, 5);
                sameTransform<RgbF, Rgb8>(srgb, b, intent, false, 5);
                sameTransform<Rgb8, LabF>(srgb, b, intent, false, 5);
            }
        }
        for (const std::size_t field : {std::size_t{16}, std::size_t{20}})
            for (const std::uint32_t space :
                 {std::uint32_t(cmsSigGrayData), std::uint32_t(cmsSigRgbData), std::uint32_t(cmsSigCmykData),
                  std::uint32_t(cmsSigLabData), std::uint32_t(cmsSigXYZData), std::uint32_t(cmsSigNamedData),
                  std::uint32_t(cmsSig15colorData), 0u, ~0u}) {
                Bytes b = base;
                put32(b, field, space);
                assert(sameOpen(b));
                sameTransform<Gray8, Rgb8>(b, srgb, 0, true, 5);
                sameTransform<Rgb8, Rgb8>(b, srgb, 1, true, 5);
                sameTransform<CmykF, Rgb8>(b, srgb, 2, true, 5);
                sameTransform<Rgb8, Cmyk8>(srgb, b, 0, false, 5);
                sameTransform<RgbF, RgbF>(srgb, b, 1, false, 5);
                sameTransform<Rgb8, XyzF>(srgb, b, 3, false, 5);
            }
    }
}

// Difference 1 when a transform is made: the white of the paper cannot be read. C reports it, takes D50 instead and
// gives other colors with AbsoluteColorimetric.
void testLostWhite(const Bytes& srgb)
{
    const Bytes good = testbed("test1.icc");
    Bytes bad = good;
    std::size_t entry = 132; // the list of parts: name, offset, size
    while (std::memcmp(&bad[entry], "wtpt", 4) != 0)
        entry += 12;
    put32(bad, entry + 4, static_cast<std::uint32_t>(bad.size()));
    put32(bad, entry + 8, 8);
    const Bytes empty = {'X', 'Y', 'Z', ' ', 0, 0, 0, 0}; // the kind of the part, and no numbers
    bad.insert(bad.end(), empty.begin(), empty.end());
    put32(bad, 0, static_cast<std::uint32_t>(bad.size()));

    std::vector<double> paper[2];
    for (const Bytes* b : {&good, &std::as_const(bad)}) {
        C c;
        const cmsHPROFILE from = c.open(*b), to = cmsCreateLab4ProfileTHR(c.context, nullptr);
        const cmsHTRANSFORM t = cmsCreateTransformTHR(c.context, from, TYPE_CMYK_8, to, TYPE_Lab_DBL, INTENT_ABSOLUTE_COLORIMETRIC, 0);
        assert(from && to && t && c.log.empty() == (b == &good));
        const Bytes noInk(4);
        std::vector<double>& lab = paper[b == &good ? 0 : 1];
        lab.resize(3);
        cmsDoTransform(t, noInk.data(), lab.data(), 1);
        cmsDeleteTransform(t);
        cmsCloseProfile(from);
        cmsCloseProfile(to);
    }
    assert(std::fabs(paper[0][0] - paper[1][0]) > 1); // silently wrong
    assert(sameOpen(bad) && (sameTransform<Cmyk8, Rgb8>(good, srgb, 3, false)) && !(sameTransform<Cmyk8, Rgb8>(bad, srgb, 3, false)));
}

// Cut at every byte, and every byte damaged. After the first 700 bytes only every step-th.
template <class F>
void testDamage(const Bytes& good, const Bytes& srgb, std::size_t step)
{
    assert(sameOpen(good));
    int open = 0, usable = 0;
    const auto use = [&](const Bytes& b, std::size_t i) {
        if (!sameOpen(b))
            return;
        ++open;
        const int intent = static_cast<int>(i % 4);
        usable += open % 2 ? sameTransform<F, RgbF>(b, srgb, intent, i % 3 == 0, 9)
                           : sameTransform<RgbF, F>(srgb, b, intent, i % 3 == 0, 9);
    };
    for (std::size_t n = 0; n < good.size(); n += n < 700 ? 1 : step)
        use(head(good, n), n);
    assert(open == 0); // difference 1: C opens most of them
    for (std::size_t i = 0; i < good.size(); i += i < 700 ? 1 : step)
        for (const int flip : {0x01, 0x80, 0xFF}) {
            Bytes b = good;
            b[i] = static_cast<std::uint8_t>(b[i] ^ flip);
            use(b, i);
        }
    assert(open > 300 && usable > 200 && usable < open);
}

void testOpen(const Bytes& srgb)
{
    assert(Profile::fromMemory({}).error().code == errc::read);
    assert(!sameOpen({}));
    assert(!sameOpen(Bytes(1000)) && !sameOpen(noise<std::uint8_t>(1000, 5)));
    assert(Profile::fromMemory("not a profile").error().code == errc::read);
    Bytes b = srgb;
    b[36] = 'x';
    assert(Profile::fromMemory(b).error().code == errc::bad_signature);
    b = srgb;
    b[8] = 9; // version 9
    assert(Profile::fromMemory(b).error().code == errc::unknown_extension);
    b = srgb;
    put32(b, 128, 101); // more parts than the 100 that Little CMS can hold
    assert(!sameOpen(b) && Profile::fromMemory(b).error().code == errc::range);
    put32(b, 128, 0); // none
    assert(sameOpen(b) && Profile::fromMemory(b)->description()->empty());
    assert(!(sameTransform<Rgb8, Rgb8>(b, srgb, 0, false)));

    // Difference 1: C opens a profile that is cut in the middle of its parts, and only calls the log callback.
    const Bytes cut = head(srgb, srgb.size() - 20);
    C c;
    const cmsHPROFILE p = c.open(cut);
    assert(p && c.log.size() == 1);
    cmsCloseProfile(p);
    assert(Profile::fromMemory(cut).error().code == errc::corruption_detected);

    // Difference 5. Never read: the size alone is refused.
    for (const std::size_t size : {(std::size_t{512} << 20) + 1, std::size_t(SIZE_MAX / 2)})
        assert(Profile::fromMemory({srgb.data(), size}).error().code == std::errc::file_too_large);

    // Text goes in without a cast.
    const std::string text(srgb.begin(), srgb.end());
    assert(Profile::fromMemory(text) && Profile::fromMemory(std::string_view(text)) &&
           Profile::fromMemory({srgb.data(), srgb.size()}));
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::vector<int>>);
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char*> &&
                  !std::is_constructible_v<Input, std::nullptr_t>);
    // A profile compiled into the program as a const char[]: it starts with a 0 and may end with one.
    struct {
        char bytes[1000] = {};
    } embedded;
    assert(srgb.size() < sizeof embedded.bytes);
    std::copy(text.begin(), text.end(), embedded.bytes);
    const auto& constant = embedded;
    assert(Input(constant.bytes).size() == 1000 && Profile::fromMemory(constant.bytes));

    // A name with letters outside of ASCII and outside of 16 bits; then a shorter one, in two languages.
    C m;
    const cmsHPROFILE named = cmsCreate_sRGBProfileTHR(m.context);
    cmsMLU* const mlu = cmsMLUalloc(m.context, 2);
    const wchar_t wide[] = {'Z', 'a', 0x17C, 0xF3, 0x142, 0x107, ' ', 0xD83C, 0xDFA8, 0xFF8C, 0}; // a file has UTF-16
    assert(cmsMLUsetWide(mlu, "pl", "PL", wide) && cmsWriteTag(named, cmsSigProfileDescriptionTag, mlu));
    const Bytes polish = cSave(named);
    assert(sameOpen(polish) &&
           *Profile::fromMemory(polish)->description() == "Za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87 \xF0\x9F\x8E\xA8\xEF\xBE\x8C");
    // Without the letter outside of 16 bits: where wchar_t has 32 bits, C loses the place of every name after one.
    Bytes older = polish; // Unicode in a profile before version 4 stays as it is
    older[8] = 2;
    assert(sameOpen(older) && Profile::fromMemory(older)->version() < 4);
    assert(*Profile::fromMemory(older)->description() == *Profile::fromMemory(polish)->description());
    cmsMLUfree(mlu);
    cmsMLU* const two = cmsMLUalloc(m.context, 2);
    assert(cmsMLUsetASCII(two, "pl", "PL", "Farba") && cmsMLUsetASCII(two, "en", "US", "Paint"));
    assert(cmsWriteTag(named, cmsSigProfileDescriptionTag, two));
    cmsMLUfree(two);
    assert(*Profile::fromMemory(cBytes(named))->description() == "Paint");

    // Unicode names of which the first says no language, and after such a name one in English: not the old kind.
    const wchar_t kana[] = {0xFF8C, 0xFF9F, ' ', 0xFFE5, 0};
    const std::string kanaUtf8 = "\xEF\xBE\x8C\xEF\xBE\x9F \xEF\xBF\xA5";
    for (const bool english : {false, true}) {
        const cmsHPROFILE q = cmsCreate_sRGBProfileTHR(m.context);
        cmsMLU* const names = cmsMLUalloc(m.context, 2);
        assert(english ? cmsMLUsetASCII(names, cmsNoLanguage, cmsNoCountry, "x") && cmsMLUsetWide(names, "en", "US", kana)
                       : cmsMLUsetWide(names, cmsNoLanguage, cmsNoCountry, kana));
        assert(cmsWriteTag(q, cmsSigProfileDescriptionTag, names));
        cmsMLUfree(names);
        const Bytes file = cBytes(q);
        const Profile w = orThrow(Profile::fromMemory(file));
        assert(sameOpen(file) && *w.description() == kanaUtf8 && *w.description() == kanaUtf8);
    }

    // Difference 6: an old profile, whose name should be ASCII, with each of the other bytes.
    const Bytes old = testbed("test5.icc");
    const std::string_view kind("desc\0\0\0\0", 8); // of the part, then its length in 4 bytes and the letters
    const auto name = static_cast<std::size_t>(std::search(old.begin(), old.end(), kind.begin(), kind.end()) - old.begin()) + 12;
    assert(Profile::fromMemory(old)->version() < 4 && old[name] >= 'A');
    for (int byte = 0x80; byte < 0x100; ++byte) {
        Bytes accent = old;
        accent[name] = static_cast<std::uint8_t>(byte);
        const std::string latin1 = {static_cast<char>(byte < 0xC0 ? 0xC2 : 0xC3), static_cast<char>(byte & 0xBF)};
        assert(sameOpen(accent) && Profile::fromMemory(accent)->description()->substr(0, 2) == latin1);
        assert(Profile::fromMemory(accent)->description()->substr(2) == Profile::fromMemory(old)->description()->substr(1));
        accent[8] = 4; // the same old kind of name in a profile that says version 4
        const Profile w = orThrow(Profile::fromMemory(accent));
        assert(sameOpen(accent) && w.description()->substr(0, 2) == latin1 && w.description()->substr(0, 2) == latin1);
    }
}

// Difference 7: using a profile does not change what is saved.
template <class F>
void sameAfterUse(const Bytes& file)
{
    const Profile p = orThrow(Profile::fromMemory(file)), lab = orThrow(Profile::lab());
    C c;
    const cmsHPROFILE raw = c.open(file), rawLab = cmsCreateLab4ProfileTHR(c.context, nullptr);
    const std::string name = *p.description();
    for (cmsUInt32Number intent = 0; intent < 4; ++intent) {
        (void)Transform<F, LabD>::create(p, lab, static_cast<Intent>(intent));
        (void)Transform<LabD, F>::create(lab, p, static_cast<Intent>(intent));
        for (const cmsHTRANSFORM t : {cmsCreateTransformTHR(c.context, raw, F::code, rawLab, TYPE_Lab_DBL, intent, 0),
                                      cmsCreateTransformTHR(c.context, rawLab, TYPE_Lab_DBL, raw, F::code, intent, 0)})
            if (t)
                cmsDeleteTransform(t);
    }
    assert(p.toMemory() && *p.toMemory() == file && *p.description() == name);
    cmsUInt32Number size = 0; // C: other bytes, or an error
    assert(!cmsSaveProfileToMem(raw, nullptr, &size) || cSave(raw) != file);
    cmsCloseProfile(raw);
    cmsCloseProfile(rawLab);
}

void testAfterUse()
{
    sameAfterUse<Cmyk8>(testbed("test1.icc"));
    sameAfterUse<Rgb8>(testbed("test3.icc"));
    Bytes older = testbed("test4.icc");
    older[8] = 2, older[9] = 0; // parts of version 4 in a profile that says 2.0: C cannot write them
    sameAfterUse<Rgb8>(older);

    const Profile builtIn = orThrow(Profile::sRgb()); // C makes these from the same values each time
    const Bytes before = *builtIn.toMemory();
    assert(builtIn.description() && (Transform<Rgb8, Rgb8>::create(builtIn, builtIn)) && *builtIn.toMemory() == before);
}

// A profile that is a list of three colors. Difference 8.
void testNamedColors()
{
    C c;
    const cmsHPROFILE made = cmsCreateProfilePlaceholder(c.context);
    cmsSetProfileVersion(made, 4.3);
    cmsSetDeviceClass(made, cmsSigNamedColorClass);
    cmsSetColorSpace(made, cmsSigRgbData);
    cmsSetPCS(made, cmsSigLabData);
    cmsNAMEDCOLORLIST* const list = cmsAllocNamedColorList(c.context, 3, 3, "", "");
    for (cmsUInt16Number i = 1; i <= 3; ++i) {
        const cmsUInt16Number lightness = static_cast<cmsUInt16Number>(i * 0x4000);
        cmsUInt16Number lab[3] = {lightness, 0x8080, 0x8080}, device[cmsMAXCHANNELS] = {lightness};
        assert(cmsAppendNamedColor(list, "color", lab, device));
    }
    assert(cmsWriteTag(made, cmsSigNamedColor2Tag, list));
    cmsFreeNamedColorList(list);
    const Bytes file = cBytes(made);
    assert(sameOpen(file));

    using Index = Format<std::uint16_t, TYPE_NAMED_COLOR_INDEX>;
    const Profile p = orThrow(Profile::fromMemory(file));
    assert(p.profileClass() == ProfileClass::NamedColor);
    const auto t = orThrow(Transform<Index, LabD>::create(p, orThrow(Profile::lab())));
    const std::vector<std::uint16_t> known = {0, 1, 2};
    const std::vector<double> good = *t.apply(known);
    assert(good[0] > 24 && good[0] < 26 && good[6] > 74 && good[6] < 76);
    for (int again = 0; again < 2; ++again) {
        const auto r = t.apply(std::vector<std::uint16_t>{0, 3, 1, 5000});
        assert(!r && r.error().code == errc::range && r.error().message == "Color 3 out of range; Color 5000 out of range");
        assert(t.apply(known) && *t.apply(known) == good); // the message does not come back
    }
    std::vector<double> out(3, 7);
    assert(t.applyInto(std::vector<std::uint16_t>{3}, out).error().code == errc::range);
    assert(out == (std::vector<double>{0, -128, -128})); // written, and not to be taken for "no color"
}

void testBuffers()
{
    const Profile srgb = orThrow(Profile::sRgb()), gray = orThrow(Profile::gray(2.2));
    const auto t = orThrow(Transform<Rgb8, Gray16>::create(srgb, gray));
    static_assert(std::is_same_v<decltype(t.apply(Bytes())), Result<std::vector<std::uint16_t>>>);

    // Difference 3: the sizes that fit are only those with the same whole number of pixels.
    const auto sizes = [](const auto& any, std::size_t inSize, std::size_t outSize, auto element) {
        using Element = decltype(element);
        for (std::size_t in = 0; in <= 13; ++in)
            for (std::size_t out = 0; out <= 13; ++out) {
                const Bytes from(in, 200);
                std::vector<Element> to(out, 7);
                const auto r = any.applyInto(from, to);
                const bool fits = in % inSize == 0 && out % outSize == 0 && in / inSize == out / outSize;
                assert(r.has_value() == fits);
                if (!r) {
                    invalid(r.error());
                    assert(to == std::vector<Element>(out, 7));
                } else {
                    assert(std::none_of(to.begin(), to.end(), [](Element x) { return x == 7; }));
                }
                const auto made = any.apply(from);
                assert(made.has_value() == (in % inSize == 0) && (!made || made->size() == in / inSize * outSize));
            }
    };
    sizes(t, 3, 1, std::uint16_t());
    sizes(orThrow(Transform<Gray8, Rgb8>::create(gray, srgb)), 1, 3, std::uint8_t());
    sizes(orThrow(Transform<Rgba8, Bgr8>::create(srgb, srgb)), 4, 3, std::uint8_t());
    invalid(t.apply(Bytes(10)).error(), "not the same whole number of pixels: 10 elements by 3 in, 3 by 1 out");
    assert(t.apply({})->empty() && t.applyInto({}, {}));

    // Another type of element does not compile.
    static_assert(!std::is_invocable_v<decltype(&Transform<Rgb8, Gray16>::apply), const Transform<Rgb8, Gray16>&,
                                       std::vector<std::uint16_t>>);

    // Difference 2: alpha.
    const Bytes rgba = {255, 0, 0, 10, 0, 255, 0, 20};
    const auto copy = orThrow(Transform<Rgba8, Bgra8>::create(srgb, srgb));
    assert(*copy.apply(rgba) == (Bytes{0, 0, 255, 10, 0, 255, 0, 20}));
    const auto widen = orThrow(Transform<Rgba8, Rgba16>::create(srgb, srgb));
    const std::vector<std::uint16_t> wide = *widen.apply(rgba);
    assert(wide[3] == 10 * 257 && wide[7] == 20 * 257);
    const auto add = orThrow(Transform<Rgb8, Rgba8>::create(srgb, srgb));
    assert(*add.apply(Bytes{1, 2, 3}) == (Bytes{1, 2, 3, 255}));
    assert((*orThrow(Transform<Rgb8, RgbaF>::create(srgb, srgb)).apply(Bytes{0, 0, 0}))[3] == 1.0f);
    Bytes out(4, 77);
    assert(add.applyInto(Bytes{1, 2, 3}, out) && out == (Bytes{1, 2, 3, 77}));
    assert(*orThrow(Transform<Rgba8, Rgb8>::create(srgb, srgb)).apply(rgba) == (Bytes{255, 0, 0, 0, 255, 0}));

    // In place: the same bytes per pixel.
    const auto swap = orThrow(Transform<Rgb8, Bgr8>::create(srgb, orThrow(Profile::rgb(kD65, kRec709, 1.8))));
    const Bytes original = noise<std::uint8_t>(3000, 3);
    Bytes place = original;
    assert(swap.applyInto(place, place) && place == *swap.apply(original) && place != original);

    // In place with alpha: only when C does not write it over a color. Difference 3.
    const auto over = [&](const auto& any, bool allowed) {
        static_assert(std::is_same_v<decltype(any.apply(original)), Result<Bytes>>);
        Bytes both = original;
        const auto done = any.applyInto(both, both);
        assert(done.has_value() == allowed && std::decay_t<decltype(any)>::inPlace == allowed);
        if (allowed)
            assert(both == *any.apply(original));
        else
            assert(both == original && done.error().message == "the buffers overlap");
    };
    over(orThrow(Transform<Rgba8, Bgra8>::create(srgb, srgb)), true);
    over(orThrow(Transform<Argb8, Format<std::uint8_t, TYPE_ABGR_8>>::create(srgb, srgb)), true);
    over(orThrow(Transform<Rgba8, Argb8>::create(srgb, srgb)), false);
    static_assert(!Transform<Rgba8, GrayA16>::inPlace && !Transform<Rgb8, Rgb16>::inPlace && !Transform<Rgba8, Rgb8>::inPlace);
    // Alpha in other bytes: C would divide by it after it is swapped.
    static_assert(!Transform<Format<std::uint16_t, TYPE_RGBA_16_PREMUL>, Format<std::uint16_t, TYPE_RGBA_16_SE>>::inPlace);
    static_assert(Transform<Format<std::uint16_t, TYPE_RGBA_16_PREMUL>, Rgba16>::inPlace);
    static_assert(Transform<Rgba8, Cmyk8>::inPlace && Transform<GrayF, Rgba8>::inPlace);
    // Shifted by a pixel, and one buffer right after the other.
    place = original;
    const auto parts = span<std::uint8_t>(place);
    invalid(swap.applyInto(parts.subspan(0, 2997), parts.subspan(3)).error(), "the buffers overlap");
    invalid(swap.applyInto(parts.subspan(3), parts.subspan(0, 2997)).error(), "the buffers overlap");
    assert(place == original);
    assert(swap.applyInto(parts.subspan(0, 1500), parts.subspan(1500)) && swap.applyInto(parts.subspan(1500), parts.subspan(0, 1500)));

    // More pixels than go to C in one call.
    const std::size_t many = detail::maxPixels * 2 + 5;
    const Bytes big = noise<std::uint8_t>(many * 3, 11);
    C c;
    const cmsHPROFILE cRgb = cmsCreate_sRGBProfileTHR(c.context);
    cmsToneCurve* const curve = cmsBuildGamma(c.context, 2.2);
    const cmsHPROFILE cGray = cmsCreateGrayProfileTHR(c.context, cmsD50_xyY(), curve);
    cmsFreeToneCurve(curve);
    const cmsHTRANSFORM ct = cmsCreateTransformTHR(c.context, cRgb, TYPE_RGB_8, cGray, TYPE_GRAY_16, 0, 0);
    std::vector<std::uint16_t> expected(many);
    cmsDoTransform(ct, big.data(), expected.data(), static_cast<cmsUInt32Number>(many));
    assert(*t.apply(big) == expected);
    cmsDeleteTransform(ct);
    cmsCloseProfile(cRgb);
    cmsCloseProfile(cGray);
}

void testLifetime()
{
    static_assert(!std::is_copy_constructible_v<Profile> && std::is_nothrow_move_constructible_v<Profile>);
    using T = Transform<Rgb8, Rgb8>;
    static_assert(!std::is_copy_constructible_v<T> && std::is_nothrow_move_constructible_v<T>);
    Profile a = orThrow(Profile::sRgb()), b = std::move(a);
    T t = orThrow(T::create(b, b)), u = std::move(t);
    const std::string_view moved = "the object was moved from";
    Bytes out(3);
    invalid(a.description().error(), moved); // difference 9
    invalid(a.toMemory().error(), moved);
    invalid(a.toFile("never").error(), moved);
    assert(!fs::exists("never"));
    assert(a.colorSpace() == ColorSpace{} && a.profileClass() == ProfileClass{} && a.version() == 0);
    invalid(T::create(a, b).error(), moved);
    invalid(T::create(b, a).error(), moved);
    invalid(t.apply(Bytes(3)).error(), moved);
    invalid(t.applyInto(Bytes(3), out).error(), moved);

    // Assignment frees the old object while its context is alive.
    a = std::move(b);
    t = std::move(u);
    t = orThrow(T::create(a, orThrow(Profile::rgb(kD65, kRec709, 1.8))));
    a = orThrow(Profile::lab());
    assert(t.apply(Bytes{255, 255, 255}).value() == (Bytes{255, 255, 255}) && a.colorSpace() == ColorSpace::Lab);
}

// Memory goes back to the allocator it came from, also when the program gives Little CMS another one while a transform
// lives longer than its profiles. In C the parts made in a deleted context go to the allocator of that moment.
void testAllocator()
{
    auto t = [] {
        const Profile p = orThrow(Profile::sRgb());
        return orThrow(Transform<RgbF, RgbF>::create(p, p));
    }();
    static int foreign = 0, left = -1; // left: allocations until there is no memory; -1: never
    cmsPluginMemHandler other{};
    other.base.Magic = cmsPluginMagicNumber;
    other.base.ExpectedVersion = 2060;
    other.base.Type = cmsPluginMemHandlerSig;
    other.MallocPtr = [](cmsContext, cmsUInt32Number size) -> void* {
        if (left == 0)
            return nullptr;
        left -= left > 0;
        return std::malloc(size);
    };
    other.ReallocPtr = [](cmsContext, void* p, cmsUInt32Number size) { return std::realloc(p, size); };
    other.FreePtr = [](cmsContext, void* p) { ++foreign, std::free(p); };
    // Kept to the end of the program: nothing puts the first allocator of the global context back. Later contexts
    // copy it, so everything that follows uses one pair of functions.
    assert(cmsPlugin(&other));
    { const auto gone = std::move(t); }
    assert(foreign == 2); // C itself frees the bare context that way (cmsDeleteContext), here two of them

    // Saving a built-in profile without memory is an error, never an empty profile, and leaves the old file alone.
    const Profile p = orThrow(Profile::sRgb());
    const Bytes saved = *p.toMemory();
    const fs::path file = fs::temp_directory_path() / ("lcms_test_" + std::to_string(std::random_device{}()) + ".icc");
    assert(p.toFile(file));
    int failures = 0;
    for (bool done = false; !done; ++failures) {
        left = failures;
        const auto r = p.toMemory();
        left = failures;
        const auto f = p.toFile(file);
        left = -1;
        done = r.has_value();
        assert(f.has_value() == done && (done ? *r == saved : r.error().code.category() == category()));
        assert(readAll(file) == saved);
    }
    assert(failures > 3 && fs::remove(file));
}

void testThreads(const Bytes& srgb)
{
    // One transform, many threads: C keeps its one-pixel cache on the stack.
    const auto t = orThrow(Transform<Cmyk8, Rgb8>::create(orThrow(Profile::fromMemory(testbed("test1.icc"))),
                                                          orThrow(Profile::fromMemory(srgb))));
    std::vector<Bytes> in, expected;
    for (std::uint32_t i = 0; i < 4; ++i) {
        in.push_back(noise<std::uint8_t>(4 * 5000, i));
        expected.push_back(*t.apply(in.back()));
    }
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < 4; ++i)
        threads.emplace_back([&, i] {
            for (int round = 0; round < 20; ++round) {
                if (*t.apply(in[i]) != expected[i])
                    ++bad;
                // At the same time objects are made and fail, each thread with its own message.
                Bytes damaged = srgb;
                put32(damaged, 12, 0x61616100u + static_cast<std::uint32_t>(i));
                const auto p = Profile::fromMemory(damaged);
                if (p || p.error().message != "Unsupported device class '0x6161610" + std::to_string(i) + "'")
                    ++bad;
            }
        });
    for (std::thread& thread : threads)
        thread.join();
    assert(bad == 0);
}

#ifdef __linux__
// Runs write() while no file can grow over 100 bytes.
template <class F>
auto stopWriting(const fs::path&, F write)
{
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit limit{};
    assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
    const rlimit small{100, limit.rlim_max};
    assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
    auto r = write();
    assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    return r;
}
#elif defined(_WIN32)
// Runs write() while the file can be opened and removed, but not written after its first 100 bytes.
template <class F>
auto stopWriting(const fs::path& file, F write)
{
    const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
    assert(h != INVALID_HANDLE_VALUE && LockFile(h, 100, 0, 1, 0));
    auto r = write();
    CloseHandle(h);
    return r;
}
#endif

void testFiles(const Bytes& srgb)
{
    std::error_code ignored;
    const fs::path dir = fs::temp_directory_path() / ("lcms_test_" + std::to_string(std::uintptr_t(&opened) ^ std::random_device{}()));
    assert(fs::create_directory(dir));
    const fs::path polish = dir / fs::path(u"za\u017C\u00F3\u0142\u0107 g\u0119\u015Bl\u0105 \u4E2D.icc"), ascii = dir / "a.icc";
    const Profile p = orThrow(Profile::fromMemory(srgb));

    assert(p.toFile(polish) && fs::exists(polish) && readAll(polish) == *p.toMemory());
    assert(*orThrow(Profile::fromFile(polish)).toMemory() == *p.toMemory());
    { // the raw C function writes the same file
        C c;
        const cmsHPROFILE raw = c.open(srgb);
        assert(cmsSaveProfileToFile(raw, ascii.string().c_str()));
        cmsCloseProfile(raw);
        assert(readAll(ascii) == readAll(polish));
    }
    // A longer file is overwritten as a whole, and an open profile does not lock its file.
    std::ofstream(ascii, std::ios::binary) << std::string(100000, 'x');
    assert(Profile::fromFile(ascii).error().code == errc::bad_signature);
    assert(p.toFile(ascii) && readAll(ascii) == *p.toMemory());
    const Profile fromFile = orThrow(Profile::fromFile(ascii));
    assert(fs::remove(ascii) && fromFile.description().value() == "sRGB built-in");

    const auto system = [](const Error& e, std::errc code) {
        ++errors;
        return e.code == code && e.message == e.code.message();
    };
    errno = ERANGE; // stale
    assert(system(Profile::fromFile(ascii).error(), std::errc::no_such_file_or_directory));
    assert(system(Profile::fromFile("").error(), std::errc::no_such_file_or_directory) ||
           system(Profile::fromFile("").error(), std::errc::invalid_argument));
    assert(Profile::fromFile(dir).error().code.category() == std::generic_category());
    assert(p.toFile(dir).error().code.category() == std::generic_category() && fs::is_directory(dir));
    assert(system(p.toFile(dir / "none" / "a.icc").error(), std::errc::no_such_file_or_directory));
    const fs::path nul = dir / fs::path(std::u16string(u"a\0b", 3));
    assert(system(p.toFile(nul).error(), std::errc::invalid_argument) && !fs::exists(dir / "a"));
    std::ofstream(ascii, std::ios::binary).close();
    assert(Profile::fromFile(ascii).error().code == errc::read); // empty
#ifdef __linux__
    assert(system(p.toFile("/dev/full").error(), std::errc::no_space_on_device) && fs::exists("/dev/full"));
#endif
#if defined(__linux__) || defined(_WIN32)
    // The system stops the writing in the middle of the file: nothing is left of it, also of the file that a symbolic
    // link leads to. Making a link needs rights that a user of Windows often does not have.
    const fs::path link = dir / "link.icc";
    fs::create_symlink(ascii, link, ignored);
    const bool links = fs::is_symlink(link, ignored);
    std::printf("symbolic links: %s\n", links ? "tested" : "NOT tested");
    for (const fs::path& name : {ascii, link})
        if (name == ascii || links) {
            assert(p.toFile(name) && readAll(ascii) == *p.toMemory());
            const auto cut = stopWriting(ascii, [&] { return p.toFile(name); });
            assert(!cut && cut.error().code.category() == std::generic_category() && !fs::exists(ascii));
        }
    fs::remove(link, ignored);
    std::ofstream(ascii, std::ios::binary).close();
#endif
    // Exactly one piece of the reading loop, and one byte around it.
    for (const std::size_t size : {std::size_t{65535}, std::size_t{65536}, std::size_t{65537}}) {
        Bytes padded = srgb;
        padded.resize(size);
        std::ofstream(ascii, std::ios::binary).write(reinterpret_cast<const char*>(padded.data()), static_cast<std::streamsize>(size));
        assert(orThrow(detail::readFile(ascii)) == padded && Profile::fromFile(ascii));
    }
    fs::remove_all(dir);
}

void testErrors()
{
    const auto text = [](Error e) -> std::string {
        try {
            orThrow(Result<void>(lcms::unexpected<Error>(e))); // MSVC also has ::unexpected
        } catch (const std::system_error& x) {
            assert(x.code() == e.code);
            return x.what();
        }
        return "";
    };
    const std::error_code bad = errc::bad_signature;
    assert(std::string_view(bad.category().name()) == "lcms2" && bad != std::error_code(11, std::generic_category()));
    assert(text({bad, bad.message()}) == std::system_error(bad).what() && text({bad, "why"}).find("why") == 0);
    assert(category().message(99) == "unknown error" && std::error_code(errc::undefined)); // not "no error"

    // The log never overflows, and keeps the first code.
    detail::log().size = 0;
    const std::string longText(700, 'x');
    for (cmsUInt32Number i = 5; i < 9; ++i)
        detail::onError(nullptr, i, longText.c_str());
    const auto reason = [] { return Result<void>(detail::failed()).error(); };
    const Error e = reason();
    assert(e.code == errc::read && e.message == (longText + "; " + longText).substr(0, 1023));
    detail::log().size = 0;
    detail::onError(nullptr, cmsERROR_UNDEFINED, "text");
    assert(reason().code == errc::undefined && reason().message == "text");
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert must end the test, not open a window
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    static int global = 0; // the callback of the program itself is never called, nor replaced
    cmsSetLogErrorHandler([](cmsContext, cmsUInt32Number, const char*) { ++global; });

    const Bytes srgb = cBytes(cmsCreate_sRGBProfile());
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testErrors();
    std::puts("errors");
    testBuiltIn();
    std::puts("built-in");
    testOpen(srgb);
    std::puts("open");
    testFormats(srgb);
    std::puts("formats");
    testClasses(srgb);
    testLostWhite(srgb);
    testAfterUse();
    testNamedColors();
    std::puts("classes");
    testDamage<RgbF>(srgb, srgb, 1);
    testDamage<RgbF>(testbed("test5.icc"), srgb, 7);
    testDamage<Gray8>(orThrow(orThrow(Profile::gray(2.2)).toMemory()), srgb, 1);
    testDamage<LabF>(orThrow(orThrow(Profile::lab()).toMemory()), srgb, 1);
    testBuffers();
    std::puts("buffers");
    testLifetime();
    std::puts("lifetime");
    testThreads(srgb);
    std::puts("threads");
    testAllocator();
    testFiles(srgb);
    std::puts("files");
    assert(global == 0);
    cmsSignalError(nullptr, cmsERROR_RANGE, "test");
    assert(global == 1);
    std::printf("ok: %d profiles opened, %d transforms, %d errors\n", opened, transformed, errors);
}
