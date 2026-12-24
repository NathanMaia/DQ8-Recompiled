// The launcher's parts that need no window: hashing, the ISO reader, the hash
// database's JSON, build progress and version parsing, child processes, and
// paths under a user folder whose name is not ASCII.
#include "launcher_cli.h"
#include "launcher_iso.h"
#include "launcher_json.h"
#include "launcher_payload.h"
#include "launcher_pipeline.h"
#include "launcher_process.h"
#include "launcher_sha256.h"
#include "launcher_tools.h"
#include "ui/ui_settings.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windef.h makes far and near empty macros, and the tests name a path far.
#undef far
#undef near
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace dq8::launcher;

namespace {
void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}

std::string sha(const std::string &text) {
    Sha256 hash;
    hash.update(text.data(), text.size());
    return hash.finishHex();
}

void sha256Vectors() {
    require(sha("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "SHA-256 of nothing");
    require(sha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of abc");
    const std::string million(1000000u, 'a');
    require(sha(million) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
            "SHA-256 of a million a's");
    Sha256 pieces;
    for (size_t at = 0; at < million.size(); at += 997u)
        pieces.update(million.data() + at, std::min<size_t>(997u, million.size() - at));
    require(pieces.finishHex() == sha(million), "SHA-256 in odd-sized pieces");
}

// A directory record as ISO9660 lays it out: both-endian extent and size.
std::vector<uint8_t> record(uint32_t lba, uint32_t size, bool directory, const std::string &name) {
    std::vector<uint8_t> out(33u + name.size() + ((name.size() % 2u) == 0u ? 1u : 0u), 0u);
    out[0] = static_cast<uint8_t>(out.size());
    for (int i = 0; i < 4; ++i) {
        out[2 + i] = static_cast<uint8_t>(lba >> (8 * i));
        out[9 - i] = static_cast<uint8_t>(lba >> (8 * i));
        out[10 + i] = static_cast<uint8_t>(size >> (8 * i));
        out[17 - i] = static_cast<uint8_t>(size >> (8 * i));
    }
    out[25] = directory ? 0x02u : 0x00u;
    out[28] = 1u; // volume sequence number
    out[31] = 1u;
    out[32] = static_cast<uint8_t>(name.size());
    std::memcpy(out.data() + 33, name.data(), name.size());
    return out;
}

void writeSector(std::vector<uint8_t> &image, uint32_t lba, const std::vector<std::vector<uint8_t>> &records) {
    size_t at = size_t(lba) * 2048u;
    for (const auto &rec : records) {
        std::memcpy(image.data() + at, rec.data(), rec.size());
        at += rec.size();
    }
}

void isoReader() {
    const std::string cnf = "BOOT2 = cdrom0:\\SLUS_212.07;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n";
    std::string bin(3000u, '\0');
    for (size_t i = 0; i < bin.size(); ++i)
        bin[i] = static_cast<char>(i * 7u);
    std::vector<uint8_t> image(24u * 2048u, 0u);
    // Primary volume descriptor, then the set terminator.
    uint8_t *pvd = image.data() + 16u * 2048u;
    pvd[0] = 1u;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1u;
    std::memset(pvd + 40, ' ', 32);
    std::memcpy(pvd + 40, "TEST_DISC", 9);
    const auto root = record(18u, 2048u, true, std::string(1, '\0'));
    std::memcpy(pvd + 156, root.data(), 34u);
    image[17u * 2048u] = 255u;
    std::memcpy(image.data() + 17u * 2048u + 1u, "CD001", 5);
    writeSector(image, 18u,
                {record(18u, 2048u, true, std::string(1, '\0')), record(18u, 2048u, true, std::string(1, '\1')),
                 record(19u, 2048u, true, "BIN"), record(20u, static_cast<uint32_t>(cnf.size()), false, "SYSTEM.CNF;1")});
    writeSector(image, 19u,
                {record(19u, 2048u, true, std::string(1, '\0')), record(18u, 2048u, true, std::string(1, '\1')),
                 record(21u, static_cast<uint32_t>(bin.size()), false, "TEST.BIN;1")});
    std::memcpy(image.data() + 20u * 2048u, cnf.data(), cnf.size());
    std::memcpy(image.data() + 21u * 2048u, bin.data(), bin.size());

    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "dq8-launcher-tests";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);
    const std::filesystem::path path = folder / "test.iso";
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(image.data()),
                                               static_cast<std::streamsize>(image.size()));

    IsoImage iso;
    std::string error;
    require(iso.open(pathUtf8(path), error), "the image opens: " + error);
    require(iso.volumeId() == "TEST_DISC", "volume name, trimmed");
    require(iso.entries().size() == 3u, "three entries");
    const IsoEntry *system = iso.find("system.cnf");
    require(system && !system->directory && system->size == cnf.size(), "SYSTEM.CNF, found case-insensitively");
    const IsoEntry *test = iso.find("BIN/TEST.BIN");
    require(test && test->lba == 21u, "a file in a directory, without its ;1");
    std::string text;
    require(iso.read(*system, text, error) && text == cnf, "SYSTEM.CNF reads back");
    require(bootExecutable(text) == "SLUS_212.07", "the boot executable");

    uint64_t lastDone = 0u, lastTotal = 0u;
    const std::filesystem::path out = folder / "out";
    require(iso.extract(out,
                        [&](uint64_t done, uint64_t total) {
                            lastDone = done;
                            lastTotal = total;
                            return true;
                        },
                        error),
            "the tree extracts: " + error);
    require(lastDone == lastTotal && lastTotal == cnf.size() + bin.size(), "extraction reports every byte");
    std::ifstream copied(out / "BIN" / "TEST.BIN", std::ios::binary);
    std::string back((std::istreambuf_iterator<char>(copied)), std::istreambuf_iterator<char>());
    // Closed before the folder is removed at the end: Windows does not delete an open file.
    copied.close();
    require(back == bin, "an extracted file matches byte for byte");

    const DiscInfo noHashes = inspectDisc(folder / "no-repo", path);
    require(noHashes.readable && noHashes.installProblem && !noHashes.error.empty(),
            "a source tree without its hashes is the install's fault");
    std::filesystem::create_directories(folder / "config" / "SLUS_212.07", ec);
    const auto hashes = [&](const std::string &text) {
        std::ofstream(folder / "config" / "SLUS_212.07" / "hashes.json", std::ios::trunc) << text;
        return inspectDisc(folder, path);
    };
    require(hashes("{").installProblem, "so is a broken hash list");
    const DiscInfo wrongSize = hashes(R"({"iso": {"size": 1}})");
    require(!wrongSize.installProblem && !wrongSize.supported, "another size is the disc's fault");
    require(hashes(R"({"iso": {"size": 49152}})").supported, "the expected boot file and size");

    // A crafted name that would climb out of the extraction folder.
    std::fill(image.begin() + 18 * 2048, image.begin() + 19 * 2048, uint8_t(0));
    writeSector(image, 18u,
                {record(18u, 2048u, true, std::string(1, '\0')), record(18u, 2048u, true, std::string(1, '\1')),
                 record(21u, static_cast<uint32_t>(bin.size()), false, "../ESCAPE.BIN;1")});
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        .write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
    require(!iso.open(pathUtf8(path), error), "a name with a path in it is refused");

    image.resize(10u * 2048u);
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        .write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
    require(!iso.open(pathUtf8(path), error), "a truncated image is refused");
    std::filesystem::remove_all(folder, ec);
}

void bootLines() {
    require(bootExecutable("boot2=cdrom0:\\SLES_539.74;1\n") == "SLES_539.74", "lower case, no spaces");
    require(bootExecutable("BOOT = cdrom0:\\SLPS_255.03;1\n").empty(), "a PS1 BOOT line is not a PS2 one");
    require(bootExecutable("").empty(), "no SYSTEM.CNF");
}

void jsonReader() {
    JsonValue value;
    std::string error;
    require(parseJson(R"({"iso": {"name": "DQ8_USA.iso", "sha256": "a3", "size": 4180148224},
                          "files": {"BIN/A.BIN": {"size": 2}}, "list": [1, true, null, "xé"]})",
                      value, error),
            "parses: " + error);
    require(value["iso"]["size"].number == 4180148224.0, "a large size survives");
    require(value["files"]["BIN/A.BIN"]["size"].number == 2.0, "nested objects");
    require(value["list"].array.size() == 4u && value["list"].array[3].string == "x\xC3\xA9", "arrays and escapes");
    require(value["missing"]["deeper"].kind == JsonValue::Kind::Null, "missing members read as null");
    require(!parseJson("{\"a\": }", value, error), "broken JSON is refused");
}

void progressAndVersions() {
    uint64_t done = 0u, total = 0u;
    require(parseNinjaProgress("[1234/12530] Building CXX object x.o", done, total) && done == 1234u &&
                total == 12530u,
            "a ninja progress line");
    require(!parseNinjaProgress("[x/1] nope", done, total) && !parseNinjaProgress("Linking", done, total),
            "other lines are not progress");
    require(parseVersion("cmake version 3.31.6") == std::vector<int>({3, 31, 6}), "CMake's version line");
    require(versionAtLeast(parseVersion("cmake version 3.31.6"), {3, 24}), "3.31 is at least 3.24");
    require(!versionAtLeast(parseVersion("Python 3.9.18"), {3, 10}), "3.9 is older than 3.10");
    require(versionAtLeast(parseVersion("Python 3.10.0"), {3, 10}), "3.10.0 is enough");
    require(parseVersion("1.12.1") == std::vector<int>({1, 12, 1}), "a bare version");
}

// The weights behind the compile bar: measured before the function map was
// fixed, a 10.8 MB function took about an hour and a 2.6 MB one under a minute,
// against a fraction of a second for most.
void compileCosts() {
    require(compileCost("FUN_00100000_0x100000.cpp", 4000u) < 1.01, "a small function costs one unit");
    require(compileCost("FUN_00370c30_0x370c30.cpp", 10'772'527u) > 10000.0, "10.8 MB, about an hour");
    require(compileCost("FUN_00389498_0x389498.cpp", 2'580'000u) >= kLargeCompileCost, "2.6 MB counts as large");
    require(compileCost("register_functions.cpp", 10'634'706u) == 1.0, "a table is quick whatever its size");

    const std::string object = "src/runtime/CMakeFiles/dq8_generated.dir/__/__/build/generated/SLUS_212.07/";
    require(generatedKey("Building CXX object " + object + "FUN_1.cpp.o") == "SLUS_212.07/FUN_1.cpp",
            "a ninja line names its translated file");
    require(generatedKey("src\\runtime\\x.dir\\__\\build\\generated\\SLUS_212.07-overlays\\shop\\FUN_2.cpp.obj") ==
                "SLUS_212.07-overlays/shop/FUN_2.cpp",
            "backslashes and .obj too");
    require(generatedKey("Linking CXX executable src/runtime/dq8").empty(), "other steps name none");

    // A tree with one large file compiled before and one small one not yet.
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-plan";
    const std::filesystem::path generated = root / "generated", build = root / "game";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(generated / "SLUS_212.07", ec);
    std::filesystem::create_directories(build / object, ec);
    std::ofstream(generated / "SLUS_212.07" / "FUN_00200000_0x200000.cpp") << std::string(3'000'000u, ' ');
    std::ofstream(generated / "SLUS_212.07" / "FUN_00300000_0x300000.cpp") << "small";
    std::ofstream(build / object / "FUN_00200000_0x200000.cpp.o") << "object";
    std::filesystem::last_write_time(build / object / "FUN_00200000_0x200000.cpp.o",
                                     std::filesystem::last_write_time(generated / "SLUS_212.07" /
                                                                      "FUN_00200000_0x200000.cpp") +
                                         std::chrono::seconds(5),
                                     ec);
    CompilePlan plan;
    plan.scan(generated, build);
    require(plan.files.size() == 2u && plan.pending == 1u && plan.largeLeft == 0u,
            "an object newer than its source counts as compiled");
    require(plan.compiled > kLargeCompileCost && plan.total > plan.compiled, "costs add up by size");
    require(plan.finish("Building CXX object " + object + "FUN_00300000_0x300000.cpp.o") && plan.pending == 0u &&
                plan.compiled == plan.total,
            "a finished line marks its file");
    require(!plan.finish("Linking CXX executable src/runtime/dq8"), "a link is not a translated file");
    plan.forgetCompiled();
    require(plan.pending == 2u && plan.largeLeft == 1u && plan.compiled == 0.0, "and everything can start over");
    std::filesystem::remove_all(root, ec);
}

// A release's payload: found from its manifest, unpacked once per version,
// never over a folder the launcher did not make.
void payloadUnpacking() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-payload";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path payloadDir = root / "payload";
    for (const char *dir : {"source/config", "fetch/spirv_cross-src", "deps/lib/pkgconfig", "tools/python/bin",
                            "tools/cmake/bin", "tools/ninja/bin", "tools/pkgconf/bin"})
        std::filesystem::create_directories(payloadDir / dir, ec);
    std::ofstream(payloadDir / "source" / "setup.py") << "# setup";
    std::ofstream(payloadDir / "fetch" / "spirv_cross-src" / "CMakeLists.txt") << "project(x)";
    std::ofstream(payloadDir / "deps" / "lib" / "pkgconfig" / "sdl3.pc") << "Name: SDL3";
    std::ofstream(payloadDir / "tools" / "python" / "bin" / "python3") << "python";
    const auto manifest = [&](const char *version) {
        std::ofstream(payloadDir / "payload.json", std::ios::trunc)
            << R"({"version": ")" << version << R"(", "platform": "test", "paths": {"source": "source",
               "fetch": "fetch", "deps": "deps", "python": "tools/python/bin/python3", "cmake": "tools/cmake/bin",
               "ninja": "tools/ninja/bin", "pkgconf": "tools/pkgconf/bin/pkgconf",
               "recompiler": "tools/ps2recomp/ps2_recomp"},
               "versions": {"SDL3": "3.4.16", "CMake": "4.4.4"}, "fetched": ["spirv_cross-src"]})";
    };
    manifest("v1");
    std::string error;
    std::optional<Payload> payload = loadPayload(payloadDir, error);
    require(payload && payload->version == "v1", "a payload loads from its manifest: " + error);
    require(payload->versions.size() == 2u && payload->versions[0].first == "CMake",
            "its tools in the Tools page's order");
    require(payload->recompiler.empty(), "a recompiler the payload names but lacks is built instead");
    std::filesystem::create_directories(payloadDir / "tools" / "ps2recomp", ec);
    std::ofstream(payloadDir / "tools" / "ps2recomp" / "ps2_recomp") << "recompiler";
    payload = loadPayload(payloadDir, error);
    require(payload && payload->recompiler == payloadDir / "tools" / "ps2recomp" / "ps2_recomp",
            "the payload's own recompiler is used where it has one");
    const std::filesystem::path repo = root / "games" / "DQ8Recomp-source";
    const std::vector<std::string> args = payloadCMakeArgs(*payload, repo);
    require(std::find(args.begin(), args.end(),
                      "-DFETCHCONTENT_SOURCE_DIR_SPIRV_CROSS=" +
                          (repo / "build" / "fetch" / "spirv_cross-src").generic_string()) != args.end(),
            "each fetched source stands in for its git clone");
#if defined(_WIN32)
    const char *ninja = "ninja.exe";
#else
    const char *ninja = "ninja";
#endif
    require(std::find(args.begin(), args.end(),
                      "-DCMAKE_MAKE_PROGRAM=" + (payloadDir / "tools" / "ninja" / "bin" / ninja).generic_string()) !=
                args.end(),
            "the payload's own ninja, not one cached from a release unpacked elsewhere");

    // An unzip west of UTC can date the download hours ahead, one east of it
    // hours behind.
    const auto beforeUnpack = std::filesystem::file_time_type::clock::now();
    std::filesystem::last_write_time(payloadDir / "source" / "setup.py", beforeUnpack - std::chrono::hours(9), ec);
    std::filesystem::last_write_time(payloadDir / "fetch" / "spirv_cross-src" / "CMakeLists.txt",
                                     beforeUnpack + std::chrono::hours(7), ec);
    require(unpackPayload(*payload, repo, {}, error) == Unpacked::Copied, "the first unpack copies: " + error);
    require(std::filesystem::exists(repo / "setup.py") && std::filesystem::exists(repo / "build" / "deps" / "lib"),
            "the source tree and the libraries land in the workspace");
    const auto afterUnpack = std::filesystem::file_time_type::clock::now();
    for (const std::filesystem::path &copy : {repo / "setup.py", repo / "build" / "fetch" / "spirv_cross-src" /
                                                                  "CMakeLists.txt"}) {
        const auto time = std::filesystem::last_write_time(copy, ec);
        require(time >= beforeUnpack - std::chrono::seconds(2) && time <= afterUnpack + std::chrono::seconds(2),
                "a copy is dated when it was made, not when the download says: " + pathUtf8(copy));
    }
    require(unpackPayload(*payload, repo, {}, error) == Unpacked::AlreadyThere, "the same version is not copied again");
    std::ofstream(repo / "build" / "kept.txt") << "a build";
    manifest("v2");
    payload = loadPayload(payloadDir, error);
    require(unpackPayload(*payload, repo, {}, error) == Unpacked::Copied &&
                std::filesystem::exists(repo / "build" / "kept.txt"),
            "a new version replaces the source but keeps build/");

    const std::filesystem::path checkout = root / "checkout";
    std::filesystem::create_directories(checkout / ".git", ec);
    require(unpackPayload(*payload, checkout, {}, error) == Unpacked::Failed && std::filesystem::exists(checkout / ".git"),
            "a folder the launcher did not make is left alone");
    std::filesystem::remove_all(root, ec);
}

// Windows opens no path of 260 characters or more. A release that sits in, or
// unpacks into, a folder too long for its files says which folder to shorten,
// where the copy used to stop halfway with "cannot find the path specified".
void pathLimits() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-limit";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    // A file may end right at the limit; a folder needs room left for a file.
    const std::filesystem::path files = root / "files", folders = root / "folders", at = root / "at";
    std::filesystem::create_directories(files / "tests", ec);
    std::filesystem::create_directories(folders / "deep", ec);
    std::ofstream(files / "tests" / "a_long_name.txt") << "x";
    std::ofstream(folders / "deep" / "a") << "x";
    const size_t file = (at / "tests" / "a_long_name.txt").native().size();
    require(pathOverflow(files, at, file + 1u).over == 0u, "a file whose path ends at the limit fits");
    const PathOverflow overFile = pathOverflow(files, at, file);
    require(overFile.over == 1u && overFile.path == at / "tests" / "a_long_name.txt",
            "one character more does not, and it is the path named");
    const size_t folder = (at / "deep").native().size();
    require(pathOverflow(folders, at, folder + 13u).over == 0u, "a folder fits with 12 characters left for a file");
    const PathOverflow overFolder = pathOverflow(folders, at, folder + 12u);
    require(overFolder.over == 1u && overFolder.path == at / "deep", "and not with 11");
    const PathOverflow overRoot = pathOverflow(root / "nothing here", at, at.native().size() + 12u);
    require(overRoot.over == 1u && overRoot.path == at,
            "a tree whose own folder is too long is caught, though it cannot be listed");

    const auto makePayload = [&](const std::filesystem::path &dir) {
        for (const char *part : {"source", "fetch/toml11-src/tests_of_everything", "deps/lib", "tools/python/bin",
                                 "tools/cmake/bin"})
            std::filesystem::create_directories(dir / part, ec);
        std::ofstream(dir / "source" / "setup.py") << "# setup";
        std::ofstream(dir / "fetch" / "toml11-src" / "tests_of_everything" / "same_tests_multiple_configurations.txt")
            << "x";
        std::ofstream(dir / "tools" / "python" / "bin" / "python3") << "python";
        std::ofstream(dir / "payload.json")
            << R"({"version": "v1", "platform": "test", "paths": {"source": "source", "fetch": "fetch",
               "deps": "deps", "python": "tools/python/bin/python3", "cmake": "tools/cmake/bin",
               "ninja": "tools/ninja/bin", "pkgconf": "tools/pkgconf/bin/pkgconf", "recompiler": ""},
               "versions": {}, "fetched": ["toml11-src"]})";
        std::string loadError;
        const std::optional<Payload> payload = loadPayload(dir, loadError);
        require(payload.has_value(), "the payload loads: " + loadError);
        return *payload;
    };
    const std::filesystem::path longest =
        std::filesystem::path("build") / "fetch" / "toml11-src" / "tests_of_everything" /
        "same_tests_multiple_configurations.txt";

    // The game's folder is the one too long: its copies are the longer paths.
    const Payload payload = makePayload(root / "release" / "payload");
    const std::filesystem::path games = root / "a folder for the games", repo = unpackedSource(games);
    const size_t copy = (repo / longest).native().size();
    std::string error;
    require(payloadFits(payload, repo, copy + 1u, error) && error.empty(), "a release whose longest copy just fits");
    require(!payloadFits(payload, repo, copy, error), "one whose longest copy is a character too long does not");
    require(error.find("need 1 more") != std::string::npos && error.find(pathUtf8(games)) != std::string::npos &&
                error.find("Options") != std::string::npos,
            "and the game files folder is the one to change: " + error);

    // The launcher's own folder is: no folder for the game would help.
    const std::filesystem::path far = root / "a release unzipped a long way down" / "DQ8Recomp";
    const Payload deepPayload = makePayload(far / "payload");
    const size_t own = (far / "payload" / "fetch" / "toml11-src" / "tests_of_everything" /
                        "same_tests_multiple_configurations.txt")
                           .native()
                           .size();
    const std::filesystem::path nearRepo = unpackedSource(root / "g");
    require((nearRepo / longest).native().size() < own, "this test's copies are the shorter paths");
    error.clear();
    require(!payloadFits(deepPayload, nearRepo, own, error) && error.find(pathUtf8(far)) != std::string::npos &&
                error.find("Move") != std::string::npos && error.find("Options") == std::string::npos,
            "the launcher's folder is the one to move: " + error);

    // The unpack itself: refused whole on Windows, before a file is copied.
    std::filesystem::path deep = root;
    while (deep.native().size() < 200u)
        deep /= std::string(std::min<size_t>(40u, 200u - deep.native().size()), 'd');
    std::filesystem::create_directories(deep, ec);
    error.clear();
    const Unpacked unpacked = unpackPayload(payload, unpackedSource(deep), {}, error);
    if (kPathLimit != 0u) {
        require(unpacked == Unpacked::Failed && error.find("Options") != std::string::npos,
                "a folder too long for Windows is refused: " + error);
        require(!std::filesystem::exists(unpackedSource(deep), ec), "with nothing copied into it");
    } else {
        require(unpacked == Unpacked::Copied && std::filesystem::exists(unpackedSource(deep) / longest, ec),
                "where paths have no such limit, the same folder unpacks: " + error);
    }
    std::filesystem::remove_all(root, ec);
}

// A file dated after now, among CMake's inputs, had ninja regenerate
// build.ninja until it gave up; such files get now's time, other files and
// .git keep theirs.
void futureFiles() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-future";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "build" / "CMakeFiles", ec);
    std::filesystem::create_directories(root / ".git", ec);
    std::filesystem::create_directories(root / "thirdparty" / "sub", ec);
    std::ofstream(root / "CMakeLists.txt") << "project(x)";
    std::ofstream(root / "build" / "CMakeFiles" / "CMakeSystem.cmake") << "set(x)";
    std::ofstream(root / "old.cpp") << "int x;";
    std::ofstream(root / ".git" / "HEAD") << "ref: refs/heads/main";
    // A submodule's or a linked worktree's .git is a file.
    std::ofstream(root / "thirdparty" / "sub" / ".git") << "gitdir: ../../.git/modules/sub";
    const auto now = std::filesystem::file_time_type::clock::now();
    const std::filesystem::path system = root / "build" / "CMakeFiles" / "CMakeSystem.cmake";
    std::filesystem::last_write_time(root / "CMakeLists.txt", now + std::chrono::hours(7), ec);
    std::filesystem::last_write_time(system, now + std::chrono::minutes(30), ec);
    std::filesystem::last_write_time(root / "old.cpp", now - std::chrono::hours(9), ec);
    std::filesystem::last_write_time(root / ".git" / "HEAD", now + std::chrono::hours(7), ec);
    std::filesystem::last_write_time(root / "thirdparty" / "sub" / ".git", now + std::chrono::hours(7), ec);
    const FutureFiles moved = settleFutureFiles({root});
    require(moved.count == 2u && moved.failed == 0u,
            "both files dated after now move, and only they: " + std::to_string(moved.count));
    require(moved.ahead > std::chrono::hours(6) && moved.ahead <= std::chrono::hours(7),
            "how far ahead the furthest was");
    const auto after = std::filesystem::file_time_type::clock::now();
    require(std::filesystem::last_write_time(root / "CMakeLists.txt", ec) <= after &&
                std::filesystem::last_write_time(system, ec) <= after,
            "they now have the clock's time");
    require(std::filesystem::last_write_time(root / "old.cpp", ec) < now - std::chrono::hours(8),
            "an older file keeps its time");
    require(std::filesystem::last_write_time(root / ".git" / "HEAD", ec) > now + std::chrono::hours(6) &&
                std::filesystem::last_write_time(root / "thirdparty" / "sub" / ".git", ec) >
                    now + std::chrono::hours(6),
            "and .git is left alone, folder or file");
    require(settleFutureFiles({root}).count == 0u, "a second pass finds nothing");
    std::filesystem::remove_all(root, ec);
}

// Play is offered only for the launcher's own finished build of this
// workspace, release and disc.
void builtMarker() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-built";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "games";
    std::filesystem::create_directories(gamePath(repo).parent_path(), ec);
    std::filesystem::create_directories(extractedDisc(workspace), ec);
    std::ofstream(gamePath(repo)) << "game";
    const BuiltFrom from{workspace, "a1b2c3d", root / "DQ8.iso"};
    require(!launcherBuilt(repo, from), "a game built by hand does not count");
    markBuilt(repo, from);
    require(!launcherBuilt(repo, from), "nor does one whose game files are missing");
    std::ofstream(extractedDisc(workspace) / "SLUS_212.07") << "elf";
    require(launcherBuilt(repo, from), "the launcher's build with its files");
    require(!launcherBuilt(repo, {root / "elsewhere", from.version, from.disc}), "but not for another workspace");
    require(!launcherBuilt(repo, {workspace, "e4f5a6b", from.disc}), "nor for another release");
    require(!launcherBuilt(repo, {workspace, from.version, root / "other.iso"}), "nor for another disc");
    // A game folder moved whole keeps its build.
    const std::filesystem::path moved = std::filesystem::temp_directory_path() / "dq8-launcher-built-moved";
    std::filesystem::remove_all(moved, ec);
    std::filesystem::rename(root, moved, ec);
    require(launcherBuilt(moved / "repo", {moved / "games", from.version, from.disc}),
            "a game folder moved whole keeps its build");
    std::filesystem::remove_all(moved, ec);

    // A disc kept inside the game files' folder moves with it: the build
    // still plays, from the disc's new path.
    const std::filesystem::path inside = std::filesystem::temp_directory_path() / "dq8-launcher-built-inside";
    const std::filesystem::path insideMoved = std::filesystem::temp_directory_path() / "dq8-launcher-built-inside-moved";
    std::filesystem::remove_all(inside, ec);
    std::filesystem::remove_all(insideMoved, ec);
    const std::filesystem::path insideRepo = inside / "repo", insideGames = inside / "games";
    std::filesystem::create_directories(gamePath(insideRepo).parent_path(), ec);
    std::filesystem::create_directories(extractedDisc(insideGames), ec);
    std::ofstream(gamePath(insideRepo)) << "game";
    std::ofstream(extractedDisc(insideGames) / "SLUS_212.07") << "elf";
    std::ofstream(insideGames / "DQ8.iso") << "disc";
    const BuiltFrom insideFrom{insideGames, from.version, insideGames / "DQ8.iso"};
    markBuilt(insideRepo, insideFrom);
    require(launcherBuilt(insideRepo, insideFrom), "a build whose disc is inside the game files' folder plays");
    std::filesystem::rename(inside, insideMoved, ec);
    require(!ec, "the folder with the disc inside is moved: " + ec.message());
    const BuiltFrom movedFrom{insideMoved / "games", from.version, insideMoved / "games" / "DQ8.iso"};
    require(launcherBuilt(insideMoved / "repo", movedFrom), "moved whole, the build keeps its disc's new path");
    std::filesystem::remove_all(insideMoved, ec);
}

// Play waits for a finished build: clearing its marker, as a new build starts,
// leaves nothing to play until that build finishes.
void clearBuiltMarker() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-built-clear";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "games";
    std::filesystem::create_directories(gamePath(repo).parent_path(), ec);
    std::filesystem::create_directories(extractedDisc(workspace), ec);
    std::ofstream(gamePath(repo)) << "game";
    std::ofstream(extractedDisc(workspace) / "SLUS_212.07") << "elf";
    const BuiltFrom from{workspace, "a1b2c3d", root / "DQ8.iso"};
    markBuilt(repo, from);
    require(launcherBuilt(repo, from), "a finished build plays");
    require(builtMarkerPath(repo) == repo / "build" / "game" / "launcher-built.txt", "its marker sits in build/game");
    clearBuilt(repo);
    require(!launcherBuilt(repo, from), "a cleared build does not");
    clearBuilt(repo);
    require(!launcherBuilt(repo, from), "clearing again is harmless");
    std::filesystem::remove_all(root, ec);
}

// The pipeline forgets the build once the disc passes its check, since the
// extraction after it changes the game's files. A disc that fails the check
// leaves the build as it was.
void pipelineClearsMarker() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-pipeline-marker";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "games", disc = root / "DQ8.iso";
    std::filesystem::create_directories(repo / "config" / "SLUS_212.07", ec);
    std::filesystem::create_directories(gamePath(repo).parent_path(), ec);
    std::filesystem::create_directories(extractedDisc(workspace), ec);
    std::ofstream(gamePath(repo)) << "game";
    std::ofstream(extractedDisc(workspace) / "SLUS_212.07") << "elf";
    // Not a disc image: it passes the check on its hash, then extraction refuses it.
    const std::string fake = "not a disc image\n";
    std::ofstream(disc, std::ios::binary) << fake;
    const std::string discSha = sha(fake);
    const BuiltFrom from{workspace, "a1b2c3d", disc};
    markBuilt(repo, from);
    require(launcherBuilt(repo, from), "a build to start from");

    const auto writeHashes = [&](const std::string &isoSha) {
        std::ofstream(repo / "config" / "SLUS_212.07" / "hashes.json", std::ios::trunc)
            << R"({"iso": {"sha256": ")" << isoSha << R"(", "size": )" << fake.size()
            << R"(}, "files": {"BIN/A.BIN": {"size": 2, "sha256": "00"}}})";
    };
    const auto run = [&](Pipeline &pipeline) {
        PipelineOptions options;
        options.repo = repo;
        options.disc = disc;
        options.workspace = workspace;
        pipeline.start(options, ChildEnvironment{});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (pipeline.running() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        require(!pipeline.running(), "the pipeline finishes");
    };
    const auto statusOf = [](const Pipeline &pipeline, Stage stage) {
        return pipeline.stages()[static_cast<size_t>(stage)].status;
    };

    writeHashes(std::string(64u, '0'));
    {
        Pipeline pipeline;
        run(pipeline);
        require(statusOf(pipeline, Stage::CheckDisc) == StageState::Status::Failed && !pipeline.succeeded(),
                "a disc whose hash is wrong fails its check: " + pipeline.error());
        require(launcherBuilt(repo, from) && std::filesystem::exists(builtMarkerPath(repo), ec),
                "and the build stays");
    }

    writeHashes(discSha);
    {
        Pipeline pipeline;
        run(pipeline);
        require(statusOf(pipeline, Stage::CheckDisc) == StageState::Status::Done &&
                    statusOf(pipeline, Stage::ExtractDisc) == StageState::Status::Failed,
                "a disc whose hash is right passes its check, and extraction refuses it: " + pipeline.error());
        require(!std::filesystem::exists(builtMarkerPath(repo), ec) && !launcherBuilt(repo, from),
                "once the check passes, the build is forgotten");
    }
    std::filesystem::remove_all(root, ec);
}

// On Windows, a build CMake configured with anything but Visual Studio's cl
// starts over.
void configuredCompiler() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-compiler";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path build = root / "build", cl = root / "MSVC" / "14.44" / "CL.exe",
                                clang = root / "LLVM" / "clang++.exe";
    for (const std::filesystem::path &dir : {build, cl.parent_path(), clang.parent_path()})
        std::filesystem::create_directories(dir, ec);
    std::ofstream(cl) << "cl";
    std::ofstream(clang) << "clang";
    require(!configuredWith(build, "cl"), "a build not configured yet");
    const auto cache = [&](const std::filesystem::path &c, const std::filesystem::path &cxx) {
        std::ofstream(build / "CMakeCache.txt", std::ios::trunc)
            << "CMAKE_C_COMPILER:FILEPATH=" << c.generic_string() << "\nCMAKE_C_COMPILER_LAUNCHER:STRING=\n"
            << "CMAKE_CXX_COMPILER:FILEPATH=" << cxx.generic_string() << "\n";
    };
    cache(cl, cl);
    require(configuredWith(build, "cl"), "Visual Studio's cl, whatever its case");
    cache(cl, clang);
    require(!configuredWith(build, "cl"), "clang is another compiler");
    cache(root / "MSVC" / "14.38" / "cl.exe", root / "MSVC" / "14.38" / "cl.exe");
    require(!configuredWith(build, "cl"), "and so is a cl an update removed");
    std::filesystem::remove_all(root, ec);
}

// CMake's cache names the folder it was made in: a build moved since then must
// configure fresh. Slashes do not make another folder, and where the file system
// ignores case, neither does case.
void cmakeCacheMoves() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-cache-moved";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path build = root / "build", elsewhere = root / "moved" / "build";
    std::filesystem::create_directories(build, ec);
    require(!cmakeCacheMoved(root / "never-configured"), "no build folder, nothing moved");
    require(!cmakeCacheMoved(build), "no cache file, nothing moved");
    std::ofstream(build / "CMakeCache.txt", std::ios::trunc) << "CMAKE_GENERATOR:INTERNAL=Ninja\n";
    require(!cmakeCacheMoved(build), "a cache without the folder's line");
    const auto cache = [&](const std::string &made) {
        std::ofstream(build / "CMakeCache.txt", std::ios::trunc)
            << "CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_CACHEFILE_DIR:INTERNAL=" << made << "\n";
    };
    cache(pathUtf8(build));
    require(!cmakeCacheMoved(build), "a cache made in this folder");
    cache(build.generic_string());
    require(!cmakeCacheMoved(build), "the same folder with forward slashes");
    cache(build.generic_string() + "/");
    require(!cmakeCacheMoved(build), "and with a slash at the end");
    cache(pathUtf8(build));
    const std::filesystem::path before = std::filesystem::current_path();
    std::filesystem::current_path(root);
    require(!cmakeCacheMoved("build"), "a relative build folder is the same folder");
    require(!cmakeCacheMoved(std::filesystem::path(".") / "build"), "and so is ./build");
    std::filesystem::current_path(before);
    cache(pathUtf8(elsewhere));
    require(cmakeCacheMoved(build), "a cache made in another folder");
    std::string upper = pathUtf8(build);
    for (char &letter : upper)
        letter = letter >= 'a' && letter <= 'z' ? static_cast<char>(letter - 'a' + 'A') : letter;
    cache(upper);
    // Where the file system ignores case (Windows, and macOS's APFS by default)
    // the upper-case name is the same folder; where it does not, it is another.
    ec.clear();
    require(cmakeCacheMoved(build) == !std::filesystem::equivalent(utf8Path(upper), build, ec),
            "the case of a folder counts only where the file system does not ignore it");
    std::filesystem::remove_all(root, ec);
}

// The overall bar: a finished or skipped step counts whole, a running one by
// its progress, and one whose progress is unknown not at all.
void overallWeights() {
    double sum = 0.0;
    for (const double weight : kBuildStageWeight)
        sum += weight;
    require(sum > 1.0 - 1e-9 && sum < 1.0 + 1e-9, "the step weights add up to 1");

    std::array<StageState, kStageCount> stages{};
    require(overallProgress(stages) == 0.0, "nothing started, nothing done");
    stages[0].status = StageState::Status::Done;
    stages[1].status = StageState::Status::Skipped;
    stages[2].status = StageState::Status::Running;
    stages[2].progress = 0.5;
    stages[3].status = StageState::Status::Running; // progress unknown
    stages[4].status = StageState::Status::Failed;
    const double partial = overallProgress(stages);
    require(partial > 0.09 - 1e-9 && partial < 0.09 + 1e-9,
            "done and skipped whole, a running step by its progress: " + std::to_string(partial));
    for (StageState &stage : stages)
        stage.status = StageState::Status::Done;
    require(overallProgress(stages) > 0.999999 && overallProgress(stages) <= 1.0, "every step done is the whole");
    stages[6].status = StageState::Status::Running;
    stages[6].progress = 2.0;
    require(overallProgress(stages) == 1.0, "and never more than the whole");
}

// What Play runs: the game, the disc's boot file, the disc image and the
// renderer, then any extra arguments.
void gameCommandLine() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-command";
    const std::filesystem::path game = gamePath(root / "repo"), workspace = root / "games";
    const std::string disc = pathUtf8(root / "DQ8.iso");
    const std::vector<std::string> plain = gameCommand(game, workspace, disc);
    const std::vector<std::string> expected = {pathUtf8(game), pathUtf8(extractedDisc(workspace) / "SLUS_212.07"),
                                               "--iso=" + disc, "--gs=sdlgpu"};
    require(plain == expected, "the game, its boot file, the disc and the renderer");
    const std::vector<std::string> extra = gameCommand(game, workspace, disc, {"--probe"});
    require(extra.size() == expected.size() + 1u && std::equal(expected.begin(), expected.end(), extra.begin()) &&
                extra.back() == "--probe",
            "extra arguments come after those");
}

// A disc image that is not there is unreadable, and the source tree is not to
// blame for it.
void discWithoutFile() {
    const DiscInfo info = inspectDisc(std::filesystem::temp_directory_path() / "dq8-launcher-no-repo",
                                      std::filesystem::temp_directory_path() / "dq8-launcher-missing.iso");
    require(!info.readable && !info.installProblem && !info.error.empty(),
            "an image that is not there is unreadable, and not the source tree's fault: " + info.error);
}

// Linux: Tools looks for every header the game's window builds against, and
// names the packages that bring them. A Steam Deck with only the headers Tools
// used to look for passed it, then stopped in CMake on "XKB headers not found".
void linuxTools() {
    const std::filesystem::path include = std::filesystem::temp_directory_path() / "dq8-launcher-include";
    std::error_code ec;
    std::filesystem::remove_all(include, ec);
    for (const char *header : {"X11/X.h", "X11/Xlib.h", "X11/extensions/Xrandr.h", "X11/extensions/Xinerama.h",
                               "X11/Xcursor/Xcursor.h", "X11/extensions/XInput2.h", "GL/gl.h"}) {
        std::filesystem::create_directories((include / header).parent_path(), ec);
        std::ofstream(include / header) << "// a header";
    }
    const std::vector<std::string> missing = missingWindowHeaders(include);
    const auto lacks = [&](const char *header) {
        return std::find(missing.begin(), missing.end(), header) != missing.end();
    };
    require(lacks("X11/extensions/XKB.h"), "the keyboard extension's header is looked for");
    require(lacks("X11/XKBlib.h") && lacks("X11/extensions/shape.h") && lacks("X11/Xatom.h") &&
                lacks("X11/extensions/Xfixes.h"),
            "and so are the others raylib's window includes, or that those include");
    require(!lacks("X11/Xlib.h") && !lacks("GL/gl.h"), "but not the ones that are there");
    for (const std::string &header : missing)
        std::ofstream(include / header) << "// a header";
    require(missingWindowHeaders(include).empty(), "with every one of them there, nothing is missing");
    std::filesystem::remove_all(include, ec);

    // By /etc/os-release's "ID ID_LIKE".
    const auto has = [](const std::string &text, const char *part) { return text.find(part) != std::string::npos; };
    const LinuxInstall deck = linuxInstall("steamos arch", true);
    require(has(deck.command, "steamos-devmode enable") && !has(deck.command, "--needed"),
            "SteamOS unlocks its system first, and reinstalls packages it has without their headers");
    require(has(deck.command, " glibc") && has(deck.command, " linux-api-headers") && has(deck.command, " xorgproto"),
            "the C library's and the X protocol's among them: " + deck.command);
    require(has(deck.instructions, "SteamOS update") && has(deck.explanation, "passwd"),
            "and says what a SteamOS update does to them");
    const LinuxInstall arch = linuxInstall("cachyos arch", true);
    require(has(arch.command, "pacman -S --needed") && has(arch.command, " xorgproto") && has(arch.command, " libxext") &&
                !has(arch.command, "steamos"),
            "another Arch installs what it lacks: " + arch.command);
    require(has(linuxInstall("ubuntu debian", true).command, " x11proto-dev") &&
                has(linuxInstall("fedora ", true).command, " xorg-x11-proto-devel"),
            "Debian's and Fedora's names for the same headers");
    require(!has(linuxInstall("ubuntu debian", true).command, "cmake") &&
                has(linuxInstall("ubuntu debian", false).command, "cmake"),
            "a release brings its own tools; a checkout asks for them too");
    const LinuxInstall unknown = linuxInstall("void ", true);
    require(unknown.command.empty() && has(unknown.instructions, "package manager"),
            "a distribution it does not know gets no command, only what to do");
}

// Windows: Tools checks for a Windows SDK alongside Visual Studio, and offers
// a separate SDK install when the compiler is present without one.
void windowsTools() {
    require(parseWindowsSdkVersion("10.0.26100.0\\") == "10.0.26100.0", "strips the trailing slash from WindowsSDKVersion");
    require(parseWindowsSdkVersion("  10.0.22621.0\\ \r\n") == "10.0.22621.0", "and trims whitespace around it");
    require(parseWindowsSdkVersion("found") == "found", "keeps the fallback marker");
    require(parseWindowsSdkVersion("").empty() && parseWindowsSdkVersion(" \\ ").empty(),
            "empty when vcvars64.bat left no SDK");

    const auto has = [](const std::string &text, const char *part) { return text.find(part) != std::string::npos; };
    const WindowsInstall bothMissing = windowsInstall(true, true, true);
    require(has(bothMissing.command, "Microsoft.VisualStudio.2022.BuildTools") &&
                has(bothMissing.command, "--includeRecommended") && bothMissing.action &&
                bothMissing.action->label == "Install the Build Tools",
            "missing compiler installs Visual Studio Build Tools with recommended SDK");

    const WindowsInstall compilerOnlyMissing = windowsInstall(true, false, true);
    require(compilerOnlyMissing.action && compilerOnlyMissing.action->label == "Install the Build Tools",
            "missing compiler without SDK flag still installs Build Tools");

    const WindowsInstall sdkMissingPayload = windowsInstall(false, true, true);
    require(has(sdkMissingPayload.command, "Microsoft.WindowsSDK.10.0.22621") &&
                has(sdkMissingPayload.instructions, "Visual Studio Installer") && sdkMissingPayload.action &&
                sdkMissingPayload.action->label == "Install the Windows SDK",
            "missing SDK with compiler present offers a Windows SDK install in a release");

    const WindowsInstall sdkMissingCheckout = windowsInstall(false, true, false);
    require(has(sdkMissingCheckout.command, "Microsoft.WindowsSDK.10.0.22621") &&
                has(sdkMissingCheckout.command, "Kitware.CMake") && sdkMissingCheckout.action &&
                sdkMissingCheckout.action->label == "Install the Windows SDK",
            "and in a checkout alongside the other tools");

    const WindowsInstall toolsMissing = windowsInstall(false, false, false);
    require(has(toolsMissing.command, "Kitware.CMake") && !has(toolsMissing.command, "BuildTools") &&
                !has(toolsMissing.command, "WindowsSDK") && !toolsMissing.action,
            "missing CMake/Ninja/Python alone asks only for those");

#if defined(_WIN32)
    ChildEnvironment staleSdk;
    staleSdk.set = {{"WindowsSdkDir", "C:\\dq8-stale-sdk\\"}, {"WindowsSDKVersion", "0.0.0.0\\"}};
    const ToolReport report = checkTools(staleSdk, nullptr);
    require(report.tools.size() >= 2u, "Windows reports both the compiler and the Windows SDK");
    require(report.tools[0].name == "Visual Studio C++" && report.tools[0].usable(),
            "Visual Studio C++ is found on the Windows runner");
    require(report.tools[1].name == "Windows SDK" && report.tools[1].usable(),
            "Windows SDK is found on the Windows runner");
    require(!report.tools[1].version.empty() && report.tools[1].version != "0.0.0.0" &&
                report.tools[1].version.back() != '\\',
            "Windows SDK reports a clean version, ignoring stale inherited variables: " + report.tools[1].version);
#endif
}

#if defined(_WIN32)
// What the probe is for: this program run with --console-probe, printing how
// many processes share its console and whether the console's window shows.
int consoleProbe() {
    DWORD owners[64] = {};
    const DWORD total = GetConsoleProcessList(owners, 64);
    const HWND window = GetConsoleWindow();
    std::printf("console processes %lu\n", static_cast<unsigned long>(total));
    std::printf("console window visible %d\n", (window && IsWindowVisible(window)) ? 1 : 0);
    return 7;
}

// A child runs in the background, with no console window, yet its exit code
// and its output still come back.
void backgroundChild() {
    std::vector<std::string> lines;
    std::string error;
    const std::atomic<bool> never{false};
    const int code = runProcess({"cmd", "/d", "/c", "echo one& exit /b 3"}, ChildEnvironment{},
                                [&](const std::string &line) { lines.push_back(line); }, never, error);
    require(code == 3, "the exit code comes back from a background child: " + error);
    require(lines.size() == 1u && lines[0] == "one", "and its line comes back through the pipe");
}

// A background child gets a console of its own, which nothing else shares, and
// that console's window does not show.
void backgroundConsole(const std::string &self) {
    std::vector<std::string> lines;
    std::string error;
    const std::atomic<bool> never{false};
    const int code = runProcess({self, "--console-probe"}, ChildEnvironment{},
                                [&](const std::string &line) { lines.push_back(line); }, never, error);
    require(code == 7, "the probe exits 7: " + error);
    require(lines.size() == 2u && lines[0] == "console processes 1" && lines[1] == "console window visible 0",
            "the probe's console is its own, with no window showing");
}

// A folder for one test, named with this run's process id: a folder left behind
// by an earlier run of the suite is never reused.
std::filesystem::path runFolder(const std::string &name) {
    return std::filesystem::temp_directory_path() / (name + "-" + std::to_string(GetCurrentProcessId()));
}

// The stand-in for taskkill (see taskkillIsBackground): this program run as
// taskkill.exe records its arguments and its console beside itself, and exits.
int taskkillProbe(int argc, char **argv) {
    std::vector<wchar_t> module(32768u);
    GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    const std::filesystem::path record = std::filesystem::path(module.data()).parent_path() / "taskkill-console.txt";
    DWORD owners[64] = {};
    const DWORD total = GetConsoleProcessList(owners, 64);
    const HWND window = GetConsoleWindow();
    std::ofstream out(record, std::ios::binary | std::ios::trunc);
    out << "arguments";
    for (int i = 1; i < argc; ++i)
        out << ' ' << argv[i];
    out << "\nconsole processes " << static_cast<unsigned long>(total) << "\nconsole window visible "
        << ((window && IsWindowVisible(window)) ? 1 : 0) << "\n";
    return 0;
}

// The scenario (see taskkillIsBackground): this program run with --stop-scenario
// FILE cancels a sleep probe, so that stop() starts taskkill from this program's folder.
int stopScenario(const std::string &self, const std::string &file) {
    std::string error;
    const std::atomic<bool> cancel{true};
    const int code = runProcess({self, "--sleep-probe", file}, ChildEnvironment{}, {}, cancel, error);
    return code == -1 && error == "Cancelled." ? 0 : 1;
}

// stop() ends a child's tree with taskkill, and that taskkill must open no console
// window either. Windows looks for taskkill first in the folder of the program that
// starts it, so the suite runs a copy of itself from a folder that also holds a copy
// named taskkill.exe: that copy stands in for taskkill, and records its console.
// (The working directory is no place to look: NoDefaultCurrentDirectoryInExePath
// is set on some machines, and then Windows does not search it.)
void taskkillIsBackground(const std::string &self) {
    const std::filesystem::path folder = runFolder("dq8-launcher-taskkill");
    const std::filesystem::path record = folder / "taskkill-console.txt";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);
    const std::filesystem::path exe = std::filesystem::absolute(utf8Path(self), ec);
    std::filesystem::copy_file(exe, folder / "scenario.exe", ec);
    require(!ec, "a copy of the suite is made: " + ec.message());
    std::filesystem::copy_file(exe, folder / "taskkill.exe", ec);
    require(!ec, "a stand-in taskkill is made: " + ec.message());
    std::string error;
    const std::atomic<bool> never{false};
    const int code = runProcess({pathUtf8(folder / "scenario.exe"), "--stop-scenario", pathUtf8(folder / "pid.txt")},
                                ChildEnvironment{}, {}, never, error);
    std::ifstream file(record, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    file.close();
    std::filesystem::remove_all(folder, ec);
    require(code == 0, "the scenario cancels its child: " + error);
    require(text.rfind("arguments /T /F /PID ", 0) == 0, "stop() ran taskkill, which recorded: " + text);
    require(text.find("\nconsole processes 1\n") != std::string::npos &&
                text.find("\nconsole window visible 0\n") != std::string::npos,
            "the taskkill that stop() starts has a console of its own, with no window showing: " + text);
}

// What the cancellation test runs two levels down: this program run with
// --sleep-probe FILE writes its process id to FILE, then waits to be stopped.
int sleepProbe(const std::string &file) {
    const std::filesystem::path path = utf8Path(file);
    std::filesystem::path partial = path;
    partial += ".tmp";
    std::ofstream(partial, std::ios::trunc) << GetCurrentProcessId();
    // Renamed once whole, so that a reader never sees part of the number. Another process may hold the new
    // file open for a moment (a virus scanner, say), which fails the rename, so it is tried again for a while.
    std::error_code ec;
    for (int attempt = 0; attempt < 100; ++attempt) {
        std::filesystem::rename(partial, path, ec);
        if (!ec)
            break;
        Sleep(50);
    }
    Sleep(60000);
    return 0;
}

// The middle of that tree: this program run with --tree-probe FILE starts a
// sleep probe, and waits for it.
int treeProbe(const std::string &self, const std::string &file) {
    std::string error;
    const std::atomic<bool> never{false};
    return runProcess({self, "--sleep-probe", file}, ChildEnvironment{}, {}, never, error);
}

// Every run gives back the handles it took from Windows, however it ends: it
// finishes, it is cancelled, or its watcher leaves it. Once the first rounds have
// settled, forty rounds of all six kinds of run leave the count where it was. The
// allowance of 4 covers a handle a rare first use may still take; a handle kept
// per run would add far more.
void handlesReturned() {
    const auto handles = [] {
        DWORD count = 0;
        require(GetProcessHandleCount(GetCurrentProcess(), &count) != 0, "the handle count can be read");
        return static_cast<long long>(count);
    };
    const std::filesystem::path folder = runFolder("dq8-launcher-handles");
    const std::filesystem::path fileLog = folder / "to-file.log", loggedLog = folder / "logged.log";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    const std::vector<std::string> finished = {"cmd", "/d", "/c", "echo one"};
    const std::vector<std::string> slow = {"cmd", "/d", "/c", "ping -n 30 127.0.0.1 >nul"};
    const std::atomic<bool> never{false}, cancelled{true}, stopped{true};
    const auto oneRound = [&] {
        std::string error;
        require(runProcess(finished, ChildEnvironment{}, {}, never, error) == 0, "a run finishes: " + error);
        require(runProcess(slow, ChildEnvironment{}, {}, cancelled, error) == -1 && error == "Cancelled.",
                "a run is cancelled: " + error);
        require(runProcessToFile(finished, ChildEnvironment{}, fileLog, {}, never, error) == 0,
                "a run to a file finishes: " + error);
        // The watcher leaves the child to finish on its own; it is a short one.
        require(runProcessToFile(finished, ChildEnvironment{}, fileLog, {}, stopped, error) == -1,
                "a run to a file is left by its watcher: " + error);
        require(runProcessLogged(finished, ChildEnvironment{}, loggedLog, never, error) == 0,
                "a logged run finishes: " + error);
        static_cast<void>(runProcessLogged(slow, ChildEnvironment{}, loggedLog, cancelled, error));
        require(error == "Cancelled.", "a logged run is cancelled: " + error);
    };
    for (int i = 0; i < 3; ++i)
        oneRound();
    const long long before = handles();
    for (int i = 0; i < 40; ++i)
        oneRound();
    const long long grown = handles() - before;
    std::filesystem::remove_all(folder, ec);
    require(grown <= 4, "the handles of 240 runs come back, but the count grew by " + std::to_string(grown));
}

// Cancelling stops the whole tree a command started, not only its first
// process: the sleep probe, two levels down, must be gone when the run returns.
void cancelStopsTree(const std::string &self) {
    const std::filesystem::path folder = runFolder("dq8-launcher-tree");
    const std::filesystem::path pidFile = folder / "pid.txt";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);

    // Once the probe is up, the test takes a handle to it and cancels, so the
    // tree is running when it is stopped and the probe can be watched to its end.
    std::atomic<bool> cancel{false};
    HANDLE probe = nullptr;
    DWORD probeId = 0;
    std::thread waiter([&] {
        std::error_code found;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        // Tried again until the probe is taken: the id may be read before the probe is open to it.
        while (!probe && std::chrono::steady_clock::now() < deadline) {
            if (std::filesystem::exists(pidFile, found)) {
                std::ifstream(pidFile) >> probeId;
                probe = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, probeId);
            }
            if (!probe)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        cancel = true;
    });
    std::string error;
    const int code = runProcess({self, "--tree-probe", pathUtf8(pidFile)}, ChildEnvironment{}, {}, cancel, error);
    waiter.join();
    // The probe is stopped and the folder removed before any check, so that a failed check leaves neither behind.
    const bool watched = probe != nullptr;
    bool ended = false;
    if (probe) {
        // The handle, taken while the probe ran, signals once the probe has ended.
        ended = WaitForSingleObject(probe, 5000) == WAIT_OBJECT_0;
        if (!ended)
            TerminateProcess(probe, 1);
        CloseHandle(probe);
    } else if (probeId != 0) {
        // Not watched, but it may have started: it is stopped by its id if it still runs.
        if (HANDLE stray = OpenProcess(PROCESS_TERMINATE, FALSE, probeId)) {
            TerminateProcess(stray, 1);
            CloseHandle(stray);
        }
    }
    // Read before the folder goes, to tell a probe that never started from one that could not be opened.
    const std::string state = std::string("pid.txt ") + (std::filesystem::exists(pidFile, ec) ? "found" : "missing") +
                              ", probe id " + std::to_string(probeId) + ", code " + std::to_string(code) + " " + error;
    std::filesystem::remove_all(folder, ec);
    require(code == -1 && error == "Cancelled.", "the cancelled tree says so: " + error);
    require(watched, "the sleep probe under the tree could be watched: " + state);
    require(ended, "no process of the tree survives the cancel");
}
#endif

void childProcess() {
#if !defined(_WIN32)
    std::vector<std::string> lines;
    std::string error;
    const std::atomic<bool> never{false};
    const int code = runProcess({"sh", "-c", "echo one; echo two 1>&2; exit 3"}, ChildEnvironment{},
                                [&](const std::string &line) { lines.push_back(line); }, never, error);
    require(code == 3, "the exit code comes back");
    require(lines.size() == 2u && lines[0] == "one" && lines[1] == "two", "stdout and stderr, line by line");
    require(runProcess({"dq8-no-such-command"}, ChildEnvironment{}, {}, never, error) != 0,
            "a missing command fails");
    std::atomic<bool> cancel{true};
    require(runProcess({"sleep", "30"}, ChildEnvironment{}, {}, cancel, error) == -1, "cancel stops a command");
    // The background sleep keeps the pipe open after its shell is gone.
    std::atomic<bool> later{false};
    const auto started = std::chrono::steady_clock::now();
    require(runProcess({"sh", "-c", "sleep 30 & echo started; sleep 30"}, ChildEnvironment{},
                       [&](const std::string &) { later = true; }, later, error) == -1,
            "cancel stops a command whose child holds the pipe");
    require(std::chrono::steady_clock::now() - started < std::chrono::seconds(10), "without waiting for the child");
#endif
}

// Installers write to a file, which outlives the launcher, rather than a pipe.
void childProcessToFile() {
    const std::filesystem::path log = std::filesystem::temp_directory_path() / "dq8-launcher-log" / "install.log";
    std::error_code ec;
    std::filesystem::remove_all(log.parent_path(), ec);
#if defined(_WIN32)
    const std::vector<std::string> command = {"cmd", "/c", "echo one& echo two& exit /b 3"};
#else
    const std::vector<std::string> command = {"sh", "-c", "echo one; sleep 0.3; echo two 1>&2; exit 3"};
#endif
    std::vector<std::string> lines;
    std::string error;
    std::atomic<bool> stop{false};
    const int code = runProcessToFile(command, ChildEnvironment{}, log,
                                      [&](const std::string &line) { lines.push_back(line); }, stop, error);
    require(code == 3, "the exit code comes back with the output in a file: " + error);
    require(lines.size() == 2u && lines[0] == "one" && lines[1] == "two", "the file's lines, in order");
    const auto logText = [&] {
        std::ifstream file(log, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    };
    require(logText().find("one") != std::string::npos && logText().find("two") != std::string::npos,
            "and the file keeps them");
    require(runProcessToFile({"dq8-no-such-command"}, ChildEnvironment{}, log, {}, stop, error) != 0,
            "a missing command fails");

    // Closing the launcher stops the watching, not the child.
    stop = true;
#if defined(_WIN32)
    const std::vector<std::string> later = {"cmd", "/c", "ping -n 2 127.0.0.1 >nul & echo late"};
#else
    const std::vector<std::string> later = {"sh", "-c", "sleep 1; echo late"};
#endif
    const auto started = std::chrono::steady_clock::now();
    require(runProcessToFile(later, ChildEnvironment{}, log, {}, stop, error) == -1, "stop ends the watching");
    require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500), "at once");
    bool wrote = false;
    while (!wrote && std::chrono::steady_clock::now() - started < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        wrote = logText().find("late") != std::string::npos;
    }
    require(wrote, "and the child still writes its line");
    std::filesystem::remove_all(log.parent_path(), ec);
}

// A child gets one PATH, the extra directories before the launcher's own, and
// what the launcher sets replaces what it has, however it is spelled.
void childEnvironment() {
    const char *own = SDL_getenv_unsafe("PATH");
    require(own != nullptr, "the tests have a PATH");
    const std::string path = own;
#if defined(_WIN32)
    // A player's Windows spells it Path, which SDL, unlike Windows, tells
    // apart from PATH; a runner's may spell it either way.
    SDL_unsetenv_unsafe("PATH");
    SDL_setenv_unsafe("Path", path.c_str(), 1);
    SDL_setenv_unsafe("Dq8_Launcher_Test", "one", 1);
    const std::string extra = "C:\\dq8-extra";
    const std::string expected = extra + ";" + path;
    const std::vector<std::string> printEnvironment = {"cmd", "/d", "/c", "set"};
    const auto is = [](const std::string &name, const char *wanted) {
        return SDL_strcasecmp(name.c_str(), wanted) == 0;
    };
#else
    const std::string extra = "/dq8-extra";
    const std::string expected = extra + ":" + path;
    const std::vector<std::string> printEnvironment = {"sh", "-c", "env"};
    const auto is = [](const std::string &name, const char *wanted) { return name == wanted; };
#endif
    const ChildEnvironment environment{{extra}, {{"DQ8_LAUNCHER_TEST", "two"}}};
    std::vector<std::string> paths, tests;
    std::string error;
    const std::atomic<bool> never{false};
    require(runProcess(printEnvironment, environment,
                       [&](const std::string &line) {
                           const size_t equals = line.find('=');
                           if (equals == std::string::npos)
                               return;
                           const std::string name = line.substr(0, equals);
                           if (is(name, "PATH"))
                               paths.push_back(line.substr(equals + 1u));
                           if (is(name, "DQ8_LAUNCHER_TEST"))
                               tests.push_back(line.substr(equals + 1u));
                       },
                       never, error) == 0,
            "the child prints its environment: " + error);
    require(paths.size() == 1u, "the child has one PATH, not " + std::to_string(paths.size()));
    require(paths[0] == expected, "the extra directories, then the launcher's own PATH: " + paths[0]);
    require(tests.size() == 1u && tests[0] == "two", "a variable the launcher sets reaches the child once");
#if defined(_WIN32)
    // How vcvars64.bat finds the Windows SDK. With only the extra directories
    // in PATH it could not, and CMake then found cl.exe but neither rc nor mt.
    require(runProcess({"cmd", "/d", "/c", "reg", "query", "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion", "/v",
                        "ProgramFilesDir"},
                       environment, {}, never, error) == 0,
            "cmd.exe finds Windows' own commands: " + error);
#endif
}

// A Portuguese and a Greek name, in UTF-8: no single ANSI code page holds both,
// and a player's folder may be named either way.
std::filesystem::path unicodeFolder() {
    return std::filesystem::temp_directory_path() / utf8Path("dq8-launcher-Jo\xc3\xa3o-\xce\x96\xcf\x89\xce\xae");
}

// The game's settings live under the user's folder, by the UTF-8 path SDL gives.
void settingsUnderUnicodeFolder() {
    const std::filesystem::path folder = unicodeFolder();
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    const std::string path = pathUtf8(folder / "settings.ini");
    dq8::ui::Settings settings;
    settings.volume = 7;
    require(dq8::ui::saveSettings(path, settings) && std::filesystem::is_regular_file(folder / "settings.ini", ec),
            "settings save under " + path);
    dq8::ui::Settings loaded;
    require(dq8::ui::loadSettings(path, loaded) && loaded.volume == 7, "and load from there");
    std::filesystem::remove_all(folder, ec);
}

// The settings file named by the environment: DQ8_SETTINGS_FILE wins, then RECOMPLAUNCHER_DATA.
void settingsPathChoice() {
    using dq8::ui::settingsPathFromEnvironment;
    require(settingsPathFromEnvironment(nullptr, nullptr).empty(), "with no variables set, no path");
    require(settingsPathFromEnvironment("", "").empty(), "empty variables count as unset");
    require(settingsPathFromEnvironment("a.ini", "/d") == "a.ini", "the settings file wins over the data folder");
    require(settingsPathFromEnvironment(nullptr, "/d") == "/d/settings.ini", "the data folder gets settings.ini");
    require(settingsPathFromEnvironment(nullptr, "C:\\x\\") == "C:\\x\\settings.ini",
            "a data folder ending in a backslash gets no second separator");
    require(settingsPathFromEnvironment(nullptr, "C:\\x") == "C:\\x/settings.ini",
            "a data folder without a trailing separator gets a /");
}

#if defined(_WIN32)
// Removes a folder, trying again for up to 5 s: a process that vcvars64.bat starts can keep
// the batch's redirected log open for a moment after the batch has ended. Whether it is gone.
bool removeFolderSoon(const std::filesystem::path &folder) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        const bool present = std::filesystem::exists(folder, ec);
        if (!ec && !present)
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
#endif

// The build's commands run from a batch file that sets up Visual Studio first,
// and a path under a user folder that is not ASCII reaches CMake whole.
void compilerEnvironment() {
#if defined(_WIN32)
    const std::filesystem::path folder = unicodeFolder();
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);
    ChildEnvironment environment;
    environment.set = {{"WindowsSdkDir", "C:\\dq8-stale-sdk\\"}, {"WindowsSDKVersion", "0.0.0.0\\"}};
    // touch, not make_directory: CMake 3.28, the one this machine's PATH finds, makes a folder named "C:" in the
    // working directory when make_directory gets a path that starts with a drive letter, and the cleanup below
    // then leaves the folder behind.
    const std::vector<std::string> command =
        withCompilerEnvironment({"cmake", "-E", "touch", pathUtf8(folder / "made.txt")}, folder, environment);
    std::vector<std::string> lines;
    std::string error;
    const std::atomic<bool> never{false};
    require(runProcess(command, environment, [&](const std::string &line) { lines.push_back(line); }, never, error) ==
                0,
            "CMake runs after vcvars64.bat: " + error);
    require(lines.empty(), "vcvars64.bat stays silent on success");
    require(std::filesystem::is_regular_file(folder / "made.txt", ec), "and gets the path it was given");
    require(removeFolderSoon(folder), "the folder is removed once the batch lets go of its log");
#endif
}
// What the command line asks for: both forms of a value, what --play takes,
// and what is an error.
void commandLineArgs() {
    const auto parse = [](const std::vector<std::string> &args) { return parseCommandLine(args); };
    const CommandLine values = parse({"--repo", "C:/games", "--jobs", "4", "--disc=X.iso", "--workspace=W"});
    require(values.repo == "C:/games" && values.jobs == 4 && values.disc == "X.iso" && values.workspace == "W" &&
                values.error.empty(),
            "a value after its option, or after = in the same word");
    require(parse({"--jobs=8"}).jobs == 8 && !parse({"--jobs", "many"}).error.empty(), "jobs is a number");

    const CommandLine play = parse({"--play", "--mute"});
    require(play.play && play.gameArgs == std::vector<std::string>{"--mute"} && play.error.empty(),
            "under --play, an unknown option is a game argument");
    const CommandLine dashes = parse({"--play", "--", "--x"});
    require(dashes.gameArgs == std::vector<std::string>{"--x"} && dashes.error.empty(),
            "after -- everything is for the game");
    require(!parse({"--bogus"}).error.empty() && !parse({"--", "--x"}).error.empty(),
            "without --play, an unknown argument and -- are errors");
    require(!parse({"--repo"}).error.empty(), "an option with no value is an unknown one");
    const CommandLine help = parse({"--help"});
    require(help.help && !help.error.empty(), "--help asks for the usage");
    const CommandLine build = parse({"--build", "--disc", "X"});
    require(build.build && build.disc == "X" && build.error.empty(), "a build from the command line");
    const CommandLine snapshot = parse({"--snapshot", "D"});
    require(snapshot.snapshotDir == "D" && snapshot.error.empty(), "a snapshot folder");
    const CommandLine modes = parse({"--preview", "P", "--smoke", "--prepare"});
    require(modes.previewDir == "P" && modes.smoke && modes.prepare && modes.error.empty(), "the other modes");
}

void progressLines() {
    require(progressLine(1.0, "Already built") == "progress 1 Already built", "a finished step is 1");
    require(progressLine(0.12345, "Translating") == "progress 0.123 Translating", "three decimals");
    require(progressLine(0.05, "x") == "progress 0.050 x", "the zeros stay");
    require(progressLine(-1.0, "t") == "progress 0 t" && progressLine(2.0, "t") == "progress 1 t",
            "the fraction is held to 0 to 1");
    require(progressLine(0.5, "a\nb\r") == "progress 0.500 ab", "line breaks leave the text");
    require(wrongInputLine("DQ8_USA", "its hash is wrong") == "wrong-input DQ8_USA its hash is wrong",
            "a wrong input, on one line");
    require(wrongInputLine("a\n", "b\r\nc") == "wrong-input a bc", "and no line breaks in it");
}

void prepareLines() {
    std::array<StageState, kStageCount> stages{};
    require(prepareStatus(stages) == "Starting", "nothing started yet");
    stages[0].status = StageState::Status::Done;
    stages[1].status = StageState::Status::Skipped;
    require(prepareStatus(stages) == "Copy the disc's files", "the last finished step's title");
    stages[3].status = StageState::Status::Running;
    stages[3].detail = "4,812 of 12,530 files";
    stages[3].remaining = 185.0;
    require(prepareStatus(stages) == "Build the recompiler: 4,812 of 12,530 files, about 3 min left",
            "the running step, with its detail and time left");
    stages[3].detail.clear();
    stages[3].remaining = -1.0;
    require(prepareStatus(stages) == "Build the recompiler", "a running step with neither");
    for (StageState &stage : stages)
        stage.status = StageState::Status::Done;
    require(prepareStatus(stages) == "Compile the game", "all finished: the last step's title");
}

ToolCheck makeTool(const char *name, bool found, const char *problem = "", bool optional = false) {
    ToolCheck check;
    check.name = name;
    check.found = found;
    check.problem = problem;
    check.optional = optional;
    return check;
}

void toolProblems() {
    ToolReport report;
    report.tools = {makeTool("CMake", true), makeTool("Ninja", false),
                    makeTool("Python", true, "3.9.18 is older than 3.10"), makeTool("Doxygen", false, "", true)};
    report.instructions = "Install the tools first.\r\n\nThen come back.";
    report.installCommand = "winget install Kitware.CMake";
    const std::vector<std::string> expected = {"Install the tools first.", "Then come back.",
                                               "winget install Kitware.CMake",
                                               "Missing: Ninja, Python (3.9.18 is older than 3.10). Install them, then "
                                               "try again."};
    require(toolProblemLines(report) == expected, "instructions, the command, then what is missing, optional left out");
    ToolReport ready;
    ready.tools = {makeTool("CMake", true)};
    require(toolProblemLines(ready).empty(), "a ready report has nothing to say");
}

void exitStatuses() {
    require(guestExitStatus(0) == 0 && guestExitStatus(3) == 3, "a game's exit code comes back");
#if defined(_WIN32)
    require(guestExitStatus(-11) == -11, "Windows gives the code as it is");
#else
    require(guestExitStatus(-11) == 139, "a signal, 11, reads as 139, as a shell reports it");
#endif
}

void launcherPaths() {
    require(recompLauncherData(nullptr).empty() && recompLauncherData("").empty() && recompLauncherData(" \t ").empty(),
            "no value, or only spaces, is no data folder");
    require(recompLauncherData("dq8-data") == std::filesystem::path("dq8-data"), "a value is the data folder");
    const std::filesystem::path data = "dq8-data", prefs = "prefs";
    require(launcherIniPath(data, prefs) == data / "launcher.ini", "launcher.ini sits in the data folder");
    require(launcherIniPath(std::filesystem::path(), prefs) == prefs / "launcher.ini",
            "or in the preferences folder without one");
    require(workspaceFor("cli", data, "saved", "fallback") == "cli", "the command line's workspace wins");
    require(workspaceFor("", data, "saved", "fallback") == "dq8-data", "then the data folder's");
    require(workspaceFor("", std::filesystem::path(), "saved", "fallback") == "saved", "then the saved one");
    require(workspaceFor("", std::filesystem::path(), "", "fallback") == "fallback", "and last the fallback");
}

// A child's output goes to a file, and a cancel stops the child while the
// launcher waits for it.
void loggedProcess() {
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "dq8-launcher-logged";
    const std::filesystem::path log = folder / "out" / "run.log";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
#if defined(_WIN32)
    const std::vector<std::string> command = {"cmd", "/c", "echo hi& exit /b 3"};
    const std::vector<std::string> slow = {"cmd", "/c", "ping -n 30 127.0.0.1 >nul"};
#else
    const std::vector<std::string> command = {"sh", "-c", "echo hi; exit 3"};
    const std::vector<std::string> slow = {"sleep", "30"};
#endif
    std::string error;
    const std::atomic<bool> never{false};
    require(runProcessLogged(command, ChildEnvironment{}, log, never, error) == 3,
            "the exit code comes back: " + error);
    // Read and closed here: Windows keeps the next run from writing an open file.
    const auto logText = [&] {
        std::ifstream file(log, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    };
    require(logText().find("hi") != std::string::npos, "the output is in the log");
    require(runProcessLogged({"dq8-no-such-command"}, ChildEnvironment{}, log, never, error) != 0 && !error.empty(),
            "a missing command fails, and says why");

    std::atomic<bool> cancel{true};
    const auto started = std::chrono::steady_clock::now();
    static_cast<void>(runProcessLogged(slow, ChildEnvironment{}, log, cancel, error));
    require(error == "Cancelled.", "a cancelled run says so: " + error);
    require(std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
            "and does not wait out the child");
    std::filesystem::remove_all(folder, ec);
}
// The front end's calls: --play needs a finished build for its disc, and --prepare
// reports a build that is already there as done, whatever the disc's path.
void frontEndRuns(const std::string &launcherExe) {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-front-end";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "workspace";
    const std::filesystem::path disc = root / "DQ8.iso", other = root / "other.iso";
    std::filesystem::create_directories(repo / "config" / "SLUS_212.07", ec);
    std::ofstream(repo / "setup.py") << "";
    std::ofstream(repo / "config" / "SLUS_212.07" / "hashes.json") << "{}";
    std::filesystem::create_directories(gamePath(repo).parent_path(), ec);
    std::ofstream(gamePath(repo)) << "game";
    std::filesystem::create_directories(extractedDisc(workspace), ec);
    std::ofstream(extractedDisc(workspace) / "SLUS_212.07") << "elf";
    std::string out;
    const auto run = [&](std::vector<std::string> args) {
        std::vector<std::string> command = {launcherExe, "--repo", pathUtf8(repo), "--workspace", pathUtf8(workspace)};
        command.insert(command.end(), args.begin(), args.end());
        std::string error;
        const std::atomic<bool> never{false};
        out.clear();
        const int code = runProcess(command, ChildEnvironment{}, [&](const std::string &line) { out += line + "\n"; },
                                    never, error);
        require(code >= 0, "the launcher runs: " + error);
        return code;
    };
    int code = run({"--play"});
    require(code == 2, "--play needs a disc: " + out);
    code = run({"--prepare"});
    require(code == 2, "--prepare needs a disc: " + out);
    code = run({"--play", "--disc", pathUtf8(disc)});
    require(code == 40, "a game not built for this disc is exit 40: " + out);
    code = run({"--prepare", "--disc", pathUtf8(disc)});
    require(code == 1 && out.find("wrong-input game ") != std::string::npos,
            "a disc that is missing is wrong input, said in a line: " + out);
    markBuilt(repo, {workspace, "", disc});
    code = run({"--prepare", "--disc", pathUtf8(disc)});
    require(code == 0 && out.find("progress 1 Already built") != std::string::npos,
            "a finished build is ready at once: " + out);
    code = run({"--prepare", "--disc", pathUtf8(other)});
    require(code == 1 && launcherBuilt(repo, {workspace, "", disc}),
            "another disc is refused, and this disc's build stays: " + out);
    std::filesystem::remove_all(root, ec);
}

// The manifest's defaults are the game's own: each one, read as the settings
// file reads it, leaves the built-in settings as they are.
void manifestDefaults(const std::filesystem::path &repoRoot) {
    std::ifstream file(repoRoot / "recomplauncher.json", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    JsonValue manifest;
    std::string error;
    require(parseJson(text, manifest, error), "recomplauncher.json is JSON: " + error);
    require(!manifest["settings"].array.empty(), "the manifest lists settings");
    const std::string builtIn = dq8::ui::serializeSettings(dq8::ui::Settings{});
    for (const JsonValue &setting : manifest["settings"].array) {
        for (const auto &[key, value] : setting["defaults"].object) {
            const size_t slash = key.find('/');
            require(slash != std::string::npos, "a default is named section/key: " + key);
            dq8::ui::Settings parsed;
            dq8::ui::parseSettings("[" + key.substr(0, slash) + "]\n" + key.substr(slash + 1) + " = " + value.string + "\n",
                                   parsed);
            require(dq8::ui::serializeSettings(parsed) == builtIn,
                    "the manifest's default for " + key + " is the built-in one");
        }
    }
}
} // namespace

int main(int argc, char **argv) try {
#if defined(_WIN32)
    if (argc > 0 && std::filesystem::path(argv[0]).stem() == "taskkill")
        return taskkillProbe(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--console-probe") == 0)
        return consoleProbe();
    if (argc > 2 && std::strcmp(argv[1], "--tree-probe") == 0)
        return treeProbe(argv[0], argv[2]);
    if (argc > 2 && std::strcmp(argv[1], "--sleep-probe") == 0)
        return sleepProbe(argv[2]);
    if (argc > 2 && std::strcmp(argv[1], "--stop-scenario") == 0)
        return stopScenario(argv[0], argv[2]);
#endif
    sha256Vectors();
    isoReader();
    bootLines();
    jsonReader();
    progressAndVersions();
    overallWeights();
    commandLineArgs();
    progressLines();
    prepareLines();
    toolProblems();
    exitStatuses();
    launcherPaths();
    gameCommandLine();
    discWithoutFile();
    compileCosts();
    payloadUnpacking();
    pathLimits();
    futureFiles();
    builtMarker();
    clearBuiltMarker();
    pipelineClearsMarker();
    configuredCompiler();
    cmakeCacheMoves();
    linuxTools();
    windowsTools();
    childProcess();
    childProcessToFile();
    loggedProcess();
    childEnvironment();
#if defined(_WIN32)
    backgroundChild();
    backgroundConsole(argv[0]);
    taskkillIsBackground(argv[0]);
    handlesReturned();
    cancelStopsTree(argv[0]);
#endif
    settingsPathChoice();
    settingsUnderUnicodeFolder();
    compilerEnvironment();
    if (argc > 2) {
        manifestDefaults(utf8Path(argv[1]));
        frontEndRuns(argv[2]);
    }
    std::puts("PASS: launcher hashing, ISO reader, JSON, progress, compile costs, versions, child processes and "
              "their environment, paths under a non-ASCII folder");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
