#pragma once
// C++17/C++23 RAII wrapper for Little CMS 2.20: opens, makes and saves ICC color profiles and converts pixels between
// them. The pixel formats are types, so a buffer of another type does not compile and one of another length is an
// error. Errors carry the code and the text that C only gives to a callback (lcms::errc).

#include <lcms2.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <share.h>
#endif

namespace lcms {

// Everything up to Bytes is shared by the C++17 and C++23 variants below: one category object, so error codes
// compare equal in a program that mixes both standards.

// The cmsERROR_* values: e.code == lcms::errc::colorspace_check.
enum class errc {
    undefined = -1, // C gave no reason (its own value, 0, would read as "no error"); most often there is no memory
    file = cmsERROR_FILE,
    range = cmsERROR_RANGE,
    internal = cmsERROR_INTERNAL,
    null = cmsERROR_NULL,
    read = cmsERROR_READ,
    seek = cmsERROR_SEEK,
    write = cmsERROR_WRITE,
    unknown_extension = cmsERROR_UNKNOWN_EXTENSION,
    colorspace_check = cmsERROR_COLORSPACE_CHECK,
    already_defined = cmsERROR_ALREADY_DEFINED,
    bad_signature = cmsERROR_BAD_SIGNATURE,
    corruption_detected = cmsERROR_CORRUPTION_DETECTED,
    not_suitable = cmsERROR_NOT_SUITABLE,
};

} // namespace lcms

template <>
struct std::is_error_code_enum<lcms::errc> : std::true_type {};

namespace lcms {

// name() "lcms2". message() is this table; what C said about the one error is in Error::message.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "lcms2"; }
        std::string message(int c) const override
        {
            switch (static_cast<errc>(c)) {
            case errc::undefined: return "Little CMS failed and gave no reason";
            case errc::file: return "file error";
            case errc::range: return "value out of range";
            case errc::internal: return "internal error";
            case errc::null: return "null pointer";
            case errc::read: return "read error, the profile may be truncated";
            case errc::seek: return "seek error";
            case errc::write: return "write error";
            case errc::unknown_extension: return "unknown or unsupported kind of profile, tag, format or intent";
            case errc::colorspace_check: return "color spaces do not match";
            case errc::already_defined: return "already defined";
            case errc::bad_signature: return "not an ICC profile";
            case errc::corruption_detected: return "corrupted profile";
            case errc::not_suitable: return "the profiles are not suitable";
            }
            return "unknown error";
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == lcms::errc::bad_signature. The first error C reported in the call
    std::string message;  // everything C said in the call, joined with "; "; else what the wrapper found
};

using Bytes = std::vector<std::uint8_t>;

// What a transform keeps when a color does not fit in the other profile.
enum class Intent {
    Perceptual = INTENT_PERCEPTUAL, // the look of a photo
    RelativeColorimetric = INTENT_RELATIVE_COLORIMETRIC, // colors that fit stay exact, white becomes the other white
    Saturation = INTENT_SATURATION, // vivid colors, for charts
    AbsoluteColorimetric = INTENT_ABSOLUTE_COLORIMETRIC, // white too stays as it was, to simulate a paper
};

// Black point compensation: maps black to black, so that dark details stay visible. Little CMS always compensates for
// version 4 profiles with Perceptual and Saturation, and never with AbsoluteColorimetric.
enum class BlackPoint { Keep, Compensate };

// A profile can hold another value of either enum: compare it with static_cast<ColorSpace>(cmsSig...).
enum class ColorSpace : std::uint32_t {
    Gray = cmsSigGrayData,
    Rgb = cmsSigRgbData,
    Cmyk = cmsSigCmykData,
    Cmy = cmsSigCmyData,
    Lab = cmsSigLabData,
    Xyz = cmsSigXYZData,
    Luv = cmsSigLuvData,
    Yxy = cmsSigYxyData,
    YCbCr = cmsSigYCbCrData,
    Hsv = cmsSigHsvData,
    Hls = cmsSigHlsData,
};

enum class ProfileClass : std::uint32_t {
    Input = cmsSigInputClass,           // scanner, camera
    Display = cmsSigDisplayClass,       // monitor; also sRGB and the like
    Output = cmsSigOutputClass,         // printer
    Link = cmsSigLinkClass,             // two devices in one profile
    Abstract = cmsSigAbstractClass,     // changes colors in Lab or XYZ
    ColorSpace = cmsSigColorSpaceClass, // converts a color space
    NamedColor = cmsSigNamedColorClass, // a list of inks by name
};

// CIE 1931 x and y. D65, the white of most monitors, is {0.3127, 0.3290}.
struct Chromaticity {
    double x, y;
};

struct Primaries {
    Chromaticity red, green, blue;
};

// Whether T is the type of the elements of Code, and C handles such pixels without reading past them.
template <class T, cmsUInt32Number Code>
inline constexpr bool isFormat =
    // C says 0 bytes for double; half has no type in C++17
    sizeof(T) == (T_BYTES(Code) ? T_BYTES(Code) : 8) &&
    (T_FLOAT(Code) ? std::is_floating_point_v<T> && sizeof(T) > 2
                   : std::is_unsigned_v<T> && !std::is_same_v<T, bool>) &&
    // colors, and at most one element that is not a color: alpha. C mixes up the places of several
    T_CHANNELS(Code) > 0 && T_EXTRA(Code) <= 1 && T_CHANNELS(Code) + T_EXTRA(Code) < cmsMAXCHANNELS &&
    // without alpha C would divide by the element after the pixel
    (!T_PREMUL(Code) || T_EXTRA(Code) == 1) && !T_PLANAR(Code);

// The format of a pixel, as a type: T is one element of the buffer and Code a TYPE_* value of lcms2.h. For a format
// that is not listed below: using Kymc8 = lcms::Format<std::uint8_t, TYPE_KYMC_8>;
template <class T, cmsUInt32Number Code>
struct Format {
    static_assert(isFormat<T, Code>, "not a format for elements of type T, or not supported: see isFormat");

    using Element = T;
    static constexpr cmsUInt32Number code = Code;
    static constexpr std::size_t size = T_CHANNELS(Code) + T_EXTRA(Code); // elements in one pixel
    static constexpr bool alpha = T_EXTRA(Code) != 0;
    static constexpr bool alphaFirst = alpha && T_DOSWAP(Code) != T_SWAPFIRST(Code); // else it is the last element
};

// Integers use the whole range: 0 is black in Gray and Rgb, but no ink in Cmyk.
using Gray8 = Format<std::uint8_t, TYPE_GRAY_8>;
using GrayA8 = Format<std::uint8_t, TYPE_GRAYA_8>;
using Rgb8 = Format<std::uint8_t, TYPE_RGB_8>;
using Bgr8 = Format<std::uint8_t, TYPE_BGR_8>;
using Rgba8 = Format<std::uint8_t, TYPE_RGBA_8>;
using Bgra8 = Format<std::uint8_t, TYPE_BGRA_8>;
using Cmyk8 = Format<std::uint8_t, TYPE_CMYK_8>;
using Gray16 = Format<std::uint16_t, TYPE_GRAY_16>;
using GrayA16 = Format<std::uint16_t, TYPE_GRAYA_16>;
using Rgb16 = Format<std::uint16_t, TYPE_RGB_16>;
using Rgba16 = Format<std::uint16_t, TYPE_RGBA_16>;
using Cmyk16 = Format<std::uint16_t, TYPE_CMYK_16>;
// 0 to 1; inks 0 to 100.
using GrayF = Format<float, TYPE_GRAY_FLT>;
using RgbF = Format<float, TYPE_RGB_FLT>;
using RgbaF = Format<float, TYPE_RGBA_FLT>;
using CmykF = Format<float, TYPE_CMYK_FLT>;
// L* 0 to 100, a* and b* about -128 to 128. X, Y, Z: Y is 1 for white.
using LabF = Format<float, TYPE_Lab_FLT>;
using LabD = Format<double, TYPE_Lab_DBL>;
using XyzF = Format<float, TYPE_XYZ_FLT>;
using XyzD = Format<double, TYPE_XYZ_DBL>;

} // namespace lcms

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace lcms { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace lcms { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What Profile::fromMemory reads: a std::string, std::string_view, a std::vector, std::array or span of std::uint8_t, or
// a constant array. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: a profile is full of NULs, so it would be cut. Say std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A profile compiled into the program: all of the array. The last byte of a profile may be a 0, so the NUL that ends
    // a literal stays too. It does no harm: a profile says where it ends.
    template <std::size_t N>
    Input(const char (&data)[N]) : Input(std::string_view(data, N))
    {
    }

    // A buffer: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

namespace detail {

// What C reported in the current call of this thread. C calls back in the thread that called it, so the messages of
// two threads never mix. Plain memory: nothing here can throw inside a C callback.
struct Log {
    cmsUInt32Number code;
    std::size_t size;
    char text[1024];
};
inline Log& log() noexcept
{
    thread_local Log l{};
    return l;
}

inline void onError(cmsContext, cmsUInt32Number code, const char* text)
{
    Log& l = log();
    if (l.size == 0)
        l.code = code;
    const int n = std::snprintf(l.text + l.size, sizeof l.text - l.size, "%s%s", l.size ? "; " : "", text);
    if (n > 0)
        l.size = std::min<std::size_t>(l.size + static_cast<std::size_t>(n), sizeof l.text - 1);
}

using Context = std::shared_ptr<std::remove_pointer_t<cmsContext>>;

// Null when there is no memory. Every object has its own, so the error callback of the program stays as it is.
// Also empties the log: a new object starts here.
inline Context newContext()
{
    log().size = 0;
    const cmsContext c = cmsCreateContext(nullptr, nullptr);
    if (!c)
        return {};
    cmsSetLogErrorHandlerTHR(c, onError);
    return Context(c, cmsDeleteContext);
}

struct Close {
    Context context; // deleted after the profile
    void operator()(void* profile) const noexcept { cmsCloseProfile(profile); }
};
using Handle = std::unique_ptr<void, Close>;

struct Delete {
    // The transform needs no open profile, but parts of it were allocated in the contexts of both.
    Context own, from, to;
    void operator()(void* transform) const noexcept { cmsDeleteTransform(transform); }
};

struct CloseFile {
    void operator()(std::FILE* f) const noexcept { std::fclose(f); }
};
using File = std::unique_ptr<std::FILE, CloseFile>;

// Null with errno on an error. The path is not converted to a narrow string on Windows, so any letters work.
inline File openFile(const std::filesystem::path& path, bool write)
{
    if (path.native().find(std::filesystem::path::value_type()) != std::filesystem::path::string_type::npos) {
        errno = EINVAL; // C would stop at the NUL and open another file
        return {};
    }
#ifdef _WIN32
    return File(_wfsopen(path.c_str(), write ? L"wb" : L"rb", _SH_DENYNO));
#else
    return File(std::fopen(path.c_str(), write ? "wb" : "rb"));
#endif
}
inline std::error_code lastError() { return {errno ? errno : EIO, std::generic_category()}; }

constexpr std::size_t maxProfile = std::size_t{512} << 20; // MAX_MEMORY_FOR_ALLOC in cmserr.c
constexpr std::size_t maxPixels = std::size_t{1} << 20;    // in one call of C, which counts them in 32 bits

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(std::errc e, std::string why)
{
    return unexpected<Error>(Error{std::make_error_code(e), std::move(why)});
}
// C does not check its objects for NULL (it would crash), so the wrapper does.
inline unexpected<Error> movedFrom() { return fail(std::errc::invalid_argument, "the object was moved from"); }

// What C reported since the log was emptied.
inline unexpected<Error> failed()
{
    const Log& l = log();
    if (l.size == 0)
        return fail(errc::undefined);
    return unexpected<Error>(Error{l.code ? static_cast<errc>(l.code) : errc::undefined, l.text});
}

inline Result<Bytes> readFile(const std::filesystem::path& path)
{
    const File f = openFile(path, false);
    if (!f)
        return fail(lastError());
    constexpr std::size_t piece = 65536;
    Bytes data;
    for (std::size_t got = piece; got == piece;) {
        if (data.size() > maxProfile)
            return fail(std::make_error_code(std::errc::file_too_large));
        const std::size_t used = data.size();
        data.resize(used + piece);
        got = std::fread(data.data() + used, 1, piece, f.get());
        data.resize(used + got);
    }
    if (std::ferror(f.get()))
        return fail(lastError());
    return data;
}

inline Result<void> writeFile(const std::filesystem::path& path, const Bytes& data)
{
    File f = openFile(path, true);
    if (!f)
        return fail(lastError());
    errno = 0;
    std::error_code e;
    if (std::fwrite(data.data(), 1, data.size(), f.get()) != data.size())
        e = lastError();
    if (std::fclose(f.release()) != 0 && !e)
        e = lastError();
    if (!e)
        return {};
    // Half a profile is worse than none. It is not in the symbolic link that led to it, and a device is not ours to
    // remove. Only for a link: canonical() can change the meaning of other names on Windows (it drops the \\?\).
    std::error_code ignored;
    const auto written = std::filesystem::is_symlink(path, ignored) ? std::filesystem::canonical(path, ignored) : path;
    if (std::filesystem::is_regular_file(written, ignored))
        std::filesystem::remove(written, ignored);
    return fail(e);
}

} // namespace detail

template <class In, class Out>
class Transform;

// An ICC profile: says what the numbers of one device or color space look like. Move-only.
// One object must not be used from two threads at the same time, not even to make transforms from it: C reads parts
// of the profile when it needs them. After a move from it colorSpace() and the like are 0, the rest is
// std::errc::invalid_argument.
class Profile {
public:
    // Copies the profile, so `data` may go away. A profile that does not hold together is an error, also where C
    // only reports it and goes on without the missing parts; but C reads most parts later, so damage inside them
    // shows up only in description() or Transform::create.
    // Errors: bad_signature (not a profile), read (truncated or empty), corruption_detected (parts lie outside of
    // the data), unknown_extension (an unknown version or class), range, std::errc::file_too_large (over 512 MB).
    static Result<Profile> fromMemory(Input data)
    {
        if (data.size() > detail::maxProfile) // C would cut the size to 32 bits
            return detail::fail(std::make_error_code(std::errc::file_too_large));
        auto p = make([&](cmsContext c) {
            return cmsOpenProfileFromMemTHR(c, data.data(), static_cast<cmsUInt32Number>(data.size()));
        });
        if (p) {
            p->file_.assign(data.begin(), data.end());
            char kind[4] = {}; // now: once the name was read, C may give another kind
            cmsReadRawTag(p->handle_.get(), p->nameTag(), kind, sizeof kind);
            p->unicodeName_ = std::string_view(kind, sizeof kind) == "mluc";
        }
        return p;
    }

    // The same from an .icc or .icm file, which is not kept open.
    // Errors: also what the system says (std::errc::no_such_file_or_directory, ...).
    static Result<Profile> fromFile(const std::filesystem::path& path)
    {
        const auto data = detail::readFile(path);
        if (!data)
            return unexpected<Error>(data.error());
        return fromMemory(*data);
    }

    // Built in: these fail only without memory.
    static Result<Profile> sRgb() { return make(cmsCreate_sRGBProfileTHR); }
    static Result<Profile> xyz() { return make(cmsCreateXYZProfileTHR); }
    static Result<Profile> lab() // version 4, white D50
    {
        return make([](cmsContext c) { return cmsCreateLab4ProfileTHR(c, nullptr); });
    }

    // Gray with white D50. gamma: 1 is linear, 2.2 usual.
    // Errors: std::errc::invalid_argument (gamma is not over 0 and below 32768, the most that a file can hold).
    static Result<Profile> gray(double gamma)
    {
        if (!validGamma(gamma))
            return badGamma();
        return make([&](cmsContext c) -> cmsHPROFILE {
            const Curve curve(cmsBuildGamma(c, gamma));
            return curve ? cmsCreateGrayProfileTHR(c, cmsD50_xyY(), curve.get()) : nullptr;
        });
    }

    // An RGB color space from its white, its three primary colors and one gamma for all three.
    // Errors: std::errc::invalid_argument (gamma as above; the primaries lie on one line; not a number; also when there
    // is no memory, because C does not tell the two apart).
    static Result<Profile> rgb(Chromaticity white, const Primaries& primaries, double gamma)
    {
        if (!validGamma(gamma))
            return badGamma();
        const auto xyY = [](Chromaticity c) { return cmsCIExyY{c.x, c.y, 1}; };
        const cmsCIExyY w = xyY(white);
        const cmsCIExyYTRIPLE p{xyY(primaries.red), xyY(primaries.green), xyY(primaries.blue)};
        auto r = make([&](cmsContext c) -> cmsHPROFILE {
            const Curve curve(cmsBuildGamma(c, gamma));
            cmsToneCurve* const curves[] = {curve.get(), curve.get(), curve.get()};
            return curve ? cmsCreateRGBProfileTHR(c, &w, &p, curves) : nullptr;
        });
        // C gives NULL without a reason for some of these, and a profile full of NaN for others.
        if (r ? !r->hasColorants() : r.error().code == errc::undefined)
            return detail::fail(std::errc::invalid_argument, "no color space has such a white and primaries");
        return r;
    }

    // The name to show to people, in UTF-8; in English when the profile has several languages. Empty when the profile
    // has none. Errors: corruption_detected, read, unknown_extension, undefined (it has one that cannot be read).
    // Names of the old kind (before version 4) should be ASCII. Other bytes are taken for Latin-1. Such a name may come
    // with a second one in Unicode, which is not read: when only that one is there, this is empty, as in C.
    Result<std::string> description() const
    {
        if (!handle_)
            return detail::movedFrom();
        detail::log().size = 0;
        const auto get = [&](char* to, cmsUInt32Number size) {
            return cmsGetProfileInfoUTF8(handle_.get(), cmsInfoDescription, "en", "US", to, size);
        };
        if (cmsIsTag(handle_.get(), nameTag()) && !cmsReadTag(handle_.get(), nameTag()))
            return detail::failed();
        const cmsUInt32Number size = get(nullptr, 0); // with the NUL; 0 when there is no name
        if (size == 0)
            return std::string();
        std::string s(size, '\0');
        get(s.data(), size);
        s.pop_back();
        return unicodeName_ ? s : fromLatin1(s);
    }

    // What the numbers of the device are.
    ColorSpace colorSpace() const noexcept
    {
        return handle_ ? static_cast<ColorSpace>(cmsGetColorSpace(handle_.get())) : ColorSpace{};
    }
    ProfileClass profileClass() const noexcept
    {
        return handle_ ? static_cast<ProfileClass>(cmsGetDeviceClass(handle_.get())) : ProfileClass{};
    }
    // Of the ICC format, for example 2.1 or 4.4.
    double version() const noexcept { return handle_ ? cmsGetProfileVersion(handle_.get()) : 0; }

    // The content of an .icc file. For an opened profile the bytes that it was opened from, however it was used since:
    // C would write every part that it has read again, and so change names and colors a little.
    // Built-in profiles fail only without memory.
    Result<Bytes> toMemory() const
    {
        if (!handle_)
            return detail::movedFrom();
        if (!file_.empty())
            return file_;
        detail::log().size = 0;
        cmsUInt32Number size = 0;
        if (!cmsSaveProfileToMem(handle_.get(), nullptr, &size))
            return detail::failed();
        Bytes data(size);
        if (!cmsSaveProfileToMem(handle_.get(), data.data(), &size))
            return detail::failed();
        return data;
    }

    // Writes or overwrites the file, once the content is ready. When writing it fails, the file is removed.
    // Errors: also what the system says (std::errc::permission_denied, ...).
    Result<void> toFile(const std::filesystem::path& path) const
    {
        const auto data = toMemory();
        if (!data)
            return unexpected<Error>(data.error());
        return detail::writeFile(path, *data);
    }

private:
    template <class In, class Out>
    friend class Transform;

    struct FreeCurve {
        void operator()(cmsToneCurve* c) const noexcept { cmsFreeToneCurve(c); }
    };
    using Curve = std::unique_ptr<cmsToneCurve, FreeCurve>;

    explicit Profile(detail::Handle h) noexcept : handle_(std::move(h)) {}

    // open(context) gives a cmsHPROFILE or NULL.
    template <class F>
    static Result<Profile> make(F open)
    {
        detail::Context context = detail::newContext();
        if (!context)
            return detail::failed();
        void* const h = open(context.get());
        Profile p(detail::Handle(h, detail::Close{std::move(context)}));
        if (!p.handle_ || detail::log().size)
            return detail::failed();
        return p;
    }

    // C extends the sign of a byte over 0x7F, so in UTF-8 it became EF BE xx or EF BF xx, and where wchar_t has
    // 32 bits F7 BF BE xx or F7 BF BF xx, which is not even UTF-8. In Latin-1 it is C2 xx or C3 xx.
    static std::string fromLatin1(const std::string& s)
    {
        std::string out;
        for (std::size_t i = 0; i < s.size();) {
            const std::size_t skip = s.compare(i, 2, "\xF7\xBF") == 0 ? 2 : s[i] == '\xEF' ? 1 : 0;
            if (skip && (s[i + skip] == '\xBE' || s[i + skip] == '\xBF')) {
                out += s[i + skip] == '\xBE' ? '\xC2' : '\xC3';
                i += skip + 1;
            } else {
                out += s[i++];
            }
        }
        return out;
    }

    static bool validGamma(double g) noexcept { return g > 0 && g < 32768; }
    static unexpected<Error> badGamma()
    {
        return detail::fail(std::errc::invalid_argument, "gamma is not over 0 and below 32768");
    }

    // Whether the three colors are numbers that a file can hold (15 bits before the point).
    bool hasColorants() const noexcept
    {
        for (const cmsTagSignature tag : {cmsSigRedColorantTag, cmsSigGreenColorantTag, cmsSigBlueColorantTag}) {
            const auto* c = static_cast<const cmsCIEXYZ*>(cmsReadTag(handle_.get(), tag));
            if (!c || !(std::fabs(c->X) < 32768 && std::fabs(c->Y) < 32768 && std::fabs(c->Z) < 32768))
                return false;
        }
        return true;
    }

    cmsTagSignature nameTag() const noexcept // as C chooses
    {
        return cmsIsTag(handle_.get(), cmsSigProfileDescriptionMLTag) ? cmsSigProfileDescriptionMLTag
                                                                      : cmsSigProfileDescriptionTag;
    }

    detail::Handle handle_;
    Bytes file_; // empty: built in
    bool unicodeName_ = true;
};

// Converts pixels from one profile to another: Transform<Rgb8, Cmyk8>. Make it once, use it for many buffers: creating
// it costs far more than converting a row. Does not need the profiles any more. Move-only. One object may be used from
// many threads at the same time: applying it changes nothing in it.
// After a move from it every call gives std::errc::invalid_argument.
template <class In, class Out>
class Transform {
public:
    using InElement = typename In::Element;
    using OutElement = typename Out::Element;

    // Whether applyInto may write over its input: a pixel has as many bytes in both formats. C copies alpha before it
    // reads the pixels, so alpha that both have must also be in the same place and of the same kind.
    static constexpr bool inPlace =
        In::size * sizeof(InElement) == Out::size * sizeof(OutElement) &&
        (!(In::alpha && Out::alpha) ||
         (In::alphaFirst == Out::alphaFirst && ((In::code ^ Out::code) & (BYTES_SH(7) | FLOAT_SH(1) | ENDIAN16_SH(1))) == 0));

    // Errors: colorspace_check (In or Out is not a format for the color space of its profile, or the profiles do not
    // connect), corruption_detected and read (a damaged part, also when C would go on without it), not_suitable (a
    // part that is needed is missing), unknown_extension (another intent, or a Format that C cannot handle).
    static Result<Transform> create(const Profile& from, const Profile& to, Intent intent = Intent::Perceptual,
                                    BlackPoint blackPoint = BlackPoint::Keep)
    {
        if (!from.handle_ || !to.handle_)
            return detail::movedFrom();
        detail::Context own = detail::newContext();
        if (!own)
            return detail::failed();
        // C copies alpha only when asked, else the caller finds in it whatever was in the buffer.
        const cmsUInt32Number flags =
            (blackPoint == BlackPoint::Compensate ? cmsUInt32Number{cmsFLAGS_BLACKPOINTCOMPENSATION} : 0) |
            (In::alpha && Out::alpha ? cmsUInt32Number{cmsFLAGS_COPY_ALPHA} : 0);
        void* const h = cmsCreateTransformTHR(own.get(), from.handle_.get(), In::code, to.handle_.get(), Out::code,
                                              static_cast<cmsUInt32Number>(intent), flags);
        Transform t(Handle(h, detail::Delete{std::move(own), from.handle_.get_deleter().context,
                                             to.handle_.get_deleter().context}));
        if (!t.handle_ || detail::log().size)
            return detail::failed();
        return t;
    }

    // Converts all of `in` to a new buffer. Alpha is copied when both formats have it, dropped when only In has it,
    // and opaque (the largest value, 1 for float) when only Out has it.
    // Errors: std::errc::invalid_argument (`in` does not end with a whole pixel), range (a NamedColor profile has no
    // color of such a number: C reports it and gives a meaningless color).
    // Like any std::vector, the output can throw std::bad_alloc.
    Result<std::vector<OutElement>> apply(span<const InElement> in) const
    {
        constexpr OutElement opaque =
            std::is_floating_point_v<OutElement> ? OutElement(1) : (std::numeric_limits<OutElement>::max)();
        std::vector<OutElement> out(in.size() / In::size * Out::size, opaque);
        const auto done = applyInto(in, out);
        if (!done)
            return unexpected<Error>(done.error());
        return out;
    }

    // The same into the caller's memory; alpha that only Out has is left as it was. `out` may be the same memory as
    // `in` when inPlace is true.
    // Errors: std::errc::invalid_argument (not the same whole number of pixels in both, or the buffers overlap in
    // another way; nothing is written), range (as above; all of `out` is written).
    Result<void> applyInto(span<const InElement> in, span<OutElement> out) const
    {
        if (!handle_)
            return detail::movedFrom();
        std::size_t pixels = in.size() / In::size;
        if (in.size() % In::size != 0 || out.size() % Out::size != 0 || out.size() / Out::size != pixels)
            return detail::fail(std::errc::invalid_argument,
                                "not the same whole number of pixels: " + std::to_string(in.size()) + " elements by " +
                                    std::to_string(In::size) + " in, " + std::to_string(out.size()) + " by " +
                                    std::to_string(Out::size) + " out");
        const void *const inBegin = in.data(), *const inEnd = in.data() + in.size();
        const void *const outBegin = out.data(), *const outEnd = out.data() + out.size();
        const std::less<const void*> before;
        if (before(inBegin, outEnd) && before(outBegin, inEnd) && !(inPlace && inBegin == outBegin))
            return detail::fail(std::errc::invalid_argument, "the buffers overlap"); // C: silently wrong colors
        detail::log().size = 0;
        const InElement* from = in.data();
        OutElement* to = out.data();
        while (pixels > 0) {
            const std::size_t n = std::min<std::size_t>(pixels, detail::maxPixels);
            cmsDoTransform(handle_.get(), from, to, static_cast<cmsUInt32Number>(n));
            from += n * In::size;
            to += n * Out::size;
            pixels -= n;
        }
        if (detail::log().size)
            return detail::failed();
        return {};
    }

private:
    using Handle = std::unique_ptr<void, detail::Delete>;

    explicit Transform(Handle h) noexcept : handle_(std::move(h)) {}

    Handle handle_;
};

}} // namespace lcms::cxx23 or lcms::cxx17
