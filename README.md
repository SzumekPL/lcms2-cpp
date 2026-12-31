<p align="center">
  <img width="490" src="docs/logo.svg" alt="lcms2-cpp: color profiles for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-ec4899?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/lcms2-2.20-f59e0b?style=flat-square" alt="lcms2 2.20">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 21 lines in C, 7 with lcms2-cpp">

**The Little CMS you know, without the pain of C.**

A small C++17/C++23 wrapper for [Little CMS](https://github.com/mm2/Little-CMS) 2.20 (lcms2), the C library that reads ICC color profiles and converts pixels from one profile to another, for example from sRGB to the CMYK of a print shop.

- **Easy:** pixels in a `std::vector` in, pixels in a `std::vector` out.
- **Safe:** pixel formats are types, and the size of every buffer is checked.
- **Clear:** errors are values (`std::expected`) with the text from lcms2, or exceptions with `lcms::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(lcms2-cpp)
target_link_libraries(my_app PRIVATE lcms2_cpp::lcms2_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(lcms2_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE lcms2_cpp::lcms2_cpp)
```

The install puts `lcms2.h`, the library and the two C++17 headers in `lcms2_cpp` subfolders, so it does not overwrite the files of a system lcms2.

</details>

### Step 2. Use it

```cpp
#include <lcms.hpp>
#include <iostream>
#include <vector>

int main()
{
    using namespace lcms;
    const auto srgb = Profile::sRgb();
    const auto monitor = Profile::fromFile("monitor.icm");
    if (!srgb || !monitor) {
        std::cerr << "profile: " << (monitor ? srgb.error() : monitor.error()).message << '\n';
        return 1;
    }
    std::cout << monitor->description().value_or("(no name)") << ", ICC " << monitor->version() << '\n';

    // Pixel formats are in the type. Once created, a transform does not need the profiles.
    const auto t = Transform<Rgb8, Rgb8>::create(*srgb, *monitor, Intent::RelativeColorimetric, BlackPoint::Compensate);
    if (!t) {
        std::cerr << "transform: " << t.error().message << '\n';
        return 1;
    }
    const std::vector<std::uint8_t> image = {255, 0, 0, 255, 255, 255}; // two pixels
    const auto converted = t->apply(image);                             // a new std::vector
    if (!converted) {
        std::cerr << converted.error().message << '\n';
        return 1;
    }
    for (const int x : *converted)
        std::cout << x << ' ';
    std::cout << '\n';
}
```

Into your own memory, row by row, here with exceptions (`orThrow` throws `std::system_error`):

```cpp
// Colors measured in Lab, without rounding to 8 bits.
std::vector<double> labOf(const lcms::Profile& scanner, lcms::span<const std::uint16_t> rgb)
{
    using T = lcms::Transform<lcms::Rgb16, lcms::LabD>;
    const auto t = lcms::orThrow(T::create(scanner, lcms::orThrow(lcms::Profile::lab())));
    std::vector<double> lab(rgb.size());
    lcms::orThrow(t.applyInto(rgb, lab));
    return lab;
}
```

## ✨ What is gone, compared with C

- In C a pixel format is a plain number, and buffers are `void*`. A wrong format or a too short buffer silently reads and writes outside the memory. Here a buffer with another element type does not compile, and a buffer with a wrong length is an error.
- In C only a global callback gets the reason of an error, and the function returns `NULL`. Here the code and the text are in `Error`, also when many threads work at the same time. The callback of your program is not touched.
- Paths are `std::filesystem::path`, so letters outside ASCII work on Windows.

## 📖 API

Everything is in the namespace `lcms`. `Result<T>` is `std::expected<T, lcms::Error>`, `Bytes` is `std::vector<std::uint8_t>`.

| Function | What it does |
|---|---|
| `Profile::fromMemory(data)`, `Profile::fromFile(path)` | opens an ICC profile; the file does not stay open |
| `Profile::sRgb()`, `lab()`, `xyz()`, `gray(gamma)` | built-in profiles; Lab, XYZ and gray with the D50 white |
| `Profile::rgb(white, primaries, gamma)` | an RGB space from a white, three primary colors and a gamma |
| `description()` | the name in UTF-8; empty when the profile has none |
| `colorSpace()`, `profileClass()`, `version()` | the color space, the class, the ICC version |
| `toMemory()`, `toFile(path)` | the content of an `.icc` file; for an opened profile exactly the bytes from which it was made |
| `Transform<In, Out>::create(from, to, intent, blackPoint)` | a transform; by default `Intent::Perceptual` and `BlackPoint::Keep` |
| `apply(in)` | a whole buffer to a new `std::vector` |
| `applyInto(in, out)` | the same into the given memory; when `inPlace` is true, `out` can be the same buffer as `in` |
| `inPlace` | a constant: the pixel has the same number of bytes in both formats, and the alpha is the same and in the same place |

Formats: `Gray8`, `GrayA8`, `Rgb8`, `Bgr8`, `Rgba8`, `Bgra8`, `Cmyk8`; `Gray16`, `GrayA16`, `Rgb16`, `Rgba16`, `Cmyk16`; `GrayF`, `RgbF`, `RgbaF`, `CmykF` (`float`); `LabF`, `LabD`, `XyzF`, `XyzD` (`float` and `double`). For any other format from `lcms2.h`: `using Kymc8 = lcms::Format<std::uint8_t, TYPE_KYMC_8>;`. An element type that does not match the constant does not compile, and neither do planar formats, `half`, and formats with more than one extra channel.

Alpha is copied when both formats have it. When only the output has it, `apply` sets full opacity, and `applyInto` does not touch it.

You can only move the objects. You can use one transform from many threads at the same time. You cannot do this with one profile, not even to create transforms. Creating a transform costs much more than converting a row: create it once.

## 🚨 Errors

`Error` has a `code` (`std::error_code`) and a `message`. The `message` has everything that lcms2 reported in this call, and the `code` is the first of these reports.

| Code | When |
|---|---|
| `lcms::errc::bad_signature`, `read` | this is not an ICC profile; the data is cut or empty |
| `lcms::errc::corruption_detected` | the profile is damaged |
| `lcms::errc::unknown_extension` | an unknown version, class, intent or format |
| `lcms::errc::colorspace_check` | the pixel format does not match the profile, or the profiles do not match each other |
| `lcms::errc::range` | a value out of range: too many parts in a profile, a number outside the list of named colors |
| `lcms::errc::not_suitable` | the profile does not have a needed part |
| `lcms::errc::undefined` | lcms2 gave no reason, in most cases no memory |
| `std::errc::invalid_argument` | a different or not whole number of pixels; the buffers overlap; a wrong gamma, white or primaries; an object after a move |
| `std::errc::file_too_large` | a profile bigger than 512 MB (a limit of lcms2) |
| other `std::errc`, e.g. `no_such_file_or_directory` | a system error with the file |

## 🔍 Differences from the C API

These differences from C are there on purpose:

<details>
<summary><b>Show all 9 differences</b></summary>
<br>

1. Every damage that lcms2 reports is an error. C only writes some of them to a log and goes on without the missing part, so the colors silently change. A side effect: a profile that C opens with a warning does not open here.
2. Alpha is copied. Without a special flag, C leaves in it what was in the buffer.
3. Buffers with a different or not whole number of pixels are an error, and nothing is written. The same for buffers that overlap in a way that C would overwrite pixels before it reads them. C does not check this.
4. A gamma, white and primaries that make no sense (NaN, `y` equal to 0, primaries on one line) are `invalid_argument`. C gives `NULL` without a reason or a profile full of NaN.
5. A profile over 512 MB is an error. C cuts the size to 32 bits.
6. A name of the old kind (before version 4) should be in ASCII. The wrapper reads other bytes as Latin-1. C makes other letters from them, and on Linux a text that is not correct UTF-8.
7. An opened profile is saved byte for byte as it was opened. C writes again each part that it used in the meantime, so the name and the colors change a little, and sometimes saving fails. The wrapper keeps its own copy of the file for this.
8. An error that lcms2 reports while converting (e.g. a number outside the list of named colors) is an error of `apply`. C then writes a random color and goes on.
9. An object after a move gives an error. C crashes on `NULL`.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads lcms2 (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only its core as a static library. The plugins with the GPL license (`fast_float`, `threaded`), the tools and the tests of lcms2 are not built. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer lcms2 release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow). It sees only tags like `lcms2.20` and skips fix releases (`lcms2.19.1`).

</details>

## 🚧 Limits

- Not supported: writing single tags, CGATS/IT8, names of named colors, proofing, your own plugins, PostScript, formats that are planar, `half` or with several extra channels, transforms through more than two profiles, and a choice of precision flags.
- A format is a type, so when a program learns it only while it runs, it needs an `if` or a `switch` with a separate `Transform` for each format.
- When a profile name has several languages, and one of them has a character over 16 bits (e.g. an emoji), lcms2 on Linux and macOS reads the names in the next languages wrong.
- When there is no memory, the wrapper reports an error, but lcms2 itself crashes in one place where it creates a profile.
- The result of `apply` is a normal `std::vector`: when there is no memory for it, it throws `std::bad_alloc`.

## 📄 License

lcms2 uses the MIT license and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
