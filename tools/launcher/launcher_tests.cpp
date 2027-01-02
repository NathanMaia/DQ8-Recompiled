// The launcher's parts that need no window: hashing, the ISO reader, the hash
// database's JSON, build progress and version parsing, child processes, and
// paths under a user folder whose name is not ASCII.
#include "launcher_app.h"
#include "launcher_cli.h"
#include "launcher_iso.h"
#include "launcher_json.h"
#include "launcher_layout.h"
#include "launcher_pack.h"
#include "launcher_payload.h"
#include "launcher_pipeline.h"
#include "launcher_process.h"
#include "launcher_sha256.h"
#include "launcher_tools.h"
#include "ui/hdart_job.h"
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
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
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
                error.find("Game folder") != std::string::npos,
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
                error.find("Move") != std::string::npos && error.find("Game folder") == std::string::npos,
            "the launcher's folder is the one to move: " + error);

    // The unpack itself: refused whole on Windows, before a file is copied.
    std::filesystem::path deep = root;
    while (deep.native().size() < 200u)
        deep /= std::string(std::min<size_t>(40u, 200u - deep.native().size()), 'd');
    std::filesystem::create_directories(deep, ec);
    error.clear();
    const Unpacked unpacked = unpackPayload(payload, unpackedSource(deep), {}, error);
    if (kPathLimit != 0u) {
        require(unpacked == Unpacked::Failed && error.find("Game folder") != std::string::npos,
                "a folder too long for Windows is refused: " + error);
        require(!std::filesystem::exists(unpackedSource(deep), ec), "with nothing copied into it");
    } else {
        require(unpacked == Unpacked::Copied && std::filesystem::exists(unpackedSource(deep) / longest, ec),
                "where paths have no such limit, the same folder unpacks: " + error);
    }
    std::filesystem::remove_all(root, ec);
}

// Git reads core.longpaths from the environment a child gets, after the entries
// already there, so no git configuration file is written.
void gitLongPaths() {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    require(gitConfigVariables("", "core.longpaths", "true") ==
                Pairs{{"GIT_CONFIG_KEY_0", "core.longpaths"}, {"GIT_CONFIG_VALUE_0", "true"}, {"GIT_CONFIG_COUNT", "1"}},
            "with no git entries, the first one is entry 0");
    require(gitConfigVariables("2", "core.longpaths", "true") ==
                Pairs{{"GIT_CONFIG_KEY_2", "core.longpaths"}, {"GIT_CONFIG_VALUE_2", "true"}, {"GIT_CONFIG_COUNT", "3"}},
            "after two entries, the new one is entry 2 and the count is 3");
    require(gitConfigVariables("junk", "core.longpaths", "true") == gitConfigVariables("", "core.longpaths", "true"),
            "a count that is not a number leaves no entries to keep");
#if defined(_WIN32)
    // The git a child runs reads the setting, and an entry the caller gave stays beside it.
    const ChildEnvironment environment{
        {}, {{"GIT_CONFIG_COUNT", "1"}, {"GIT_CONFIG_KEY_0", "user.dq8test"}, {"GIT_CONFIG_VALUE_0", "kept"}}};
    require(!probeOutput({"git", "--version"}, environment).empty(), "git is on PATH for this test");
    require(probeOutput({"git", "config", "--get", "core.longpaths"}, environment) == "true",
            "git in a launcher child reads core.longpaths as true");
    require(probeOutput({"git", "config", "--get", "user.dq8test"}, environment) == "kept",
            "and keeps the entry the caller gave");
#endif
}

// A checkout's game build is given build/deps, where payload.py puts SDL3, as a
// release's is; with no build/deps, nothing is passed.
void checkoutLibraries() {
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-checkout";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "bare", ec);
    require(checkoutLibraryArguments(root / "bare").empty(), "with no build/deps, nothing is passed");
    std::filesystem::create_directories(root / "built" / "build" / "deps", ec);
    const std::vector<std::string> args = checkoutLibraryArguments(root / "built");
    require(args.size() == 1u && args[0].starts_with("-DCMAKE_PREFIX_PATH=") && args[0].ends_with("/build/deps") &&
                args[0].find('\\') == std::string::npos,
            "with build/deps, its folder is the prefix, with forward slashes");
    std::filesystem::remove_all(root, ec);
}

// The paths a ninja build reads and writes, from its build.ninja, measured as the
// build folder and each file would be: ninja's escapes undone, continued lines
// joined, and phony aliases and order-only inputs left out, as they name no file.
void buildPathLimits() {
    const std::filesystem::path build = std::filesystem::path("dq8") / "build" / "game";
    const size_t room = 99u; // a limit of 100 characters: a path may have 99
    const auto measured = [](const std::filesystem::path &path) { return path.lexically_normal(); };
    const auto overBy = [&](const std::filesystem::path &path) { return measured(path).native().size() - room; };

    const std::filesystem::path longOutput = build / ("src\\" + std::string(120u, 'o') + ".obj");
    const PathOverflow output = buildPathOverflow("build src\\" + std::string(120u, 'o') +
                                                      ".obj: CXX_COMPILER a.cpp\n",
                                                  build, 100u);
    require(output.path == measured(longOutput) && output.over == overBy(longOutput),
            "an output past the limit is the one named, and by how much: " + pathUtf8(output.path));
    require(buildPathOverflow("build a.obj: CXX_COMPILER a.cpp\n", build, 100u).over == 0u,
            "short paths are not past the limit");

    // "$:" is a colon and "$ " a space: measured as the characters they stand for.
    const std::filesystem::path unescaped = std::filesystem::path("F:\\" + std::string(100u, 's') + " y.cpp");
    const PathOverflow escaped = buildPathOverflow(
        "build a.obj: CXX_COMPILER F$:\\" + std::string(100u, 's') + "$ y.cpp\n", build, 100u);
    require(escaped.path == measured(build / unescaped) && escaped.over == overBy(build / unescaped),
            "ninja's escapes are undone before a path is measured");

    require(buildPathOverflow("build all: phony " + std::string(300u, 'p') + "\n", build, 100u).over == 0u,
            "a phony alias names no file");
    require(buildPathOverflow("build a.obj: CXX_COMPILER a.cpp || " + std::string(300u, 'o') + "\n", build, 100u)
                    .over == 0u,
            "order-only inputs are not measured");

    const std::filesystem::path implicit = build / std::string(120u, 'i');
    const PathOverflow implicitInput = buildPathOverflow(
        "build a.obj: CXX_COMPILER a.cpp | " + std::string(120u, 'i') + "\n", build, 100u);
    require(implicitInput.path == measured(implicit) && implicitInput.over == overBy(implicit),
            "implicit inputs are measured");

    const std::filesystem::path continued = build / std::string(120u, 'c');
    const PathOverflow continuedInput = buildPathOverflow(
        "build a.obj: CXX_COMPILER a.cpp $\r\n    " + std::string(120u, 'c') + "\r\n", build, 100u);
    require(continuedInput.path == measured(continued), "a statement continued on the next line is joined");

    const std::filesystem::path wide = std::filesystem::path(std::string(120u, 'w')) / "build";
    require(buildPathOverflow("", wide, 100u).path == measured(wide), "the build folder itself is measured");

    const PathOverflow files = filesOverflow({build / "a.txt", build / std::string(120u, 'f')}, 100u);
    require(files.path == measured(build / std::string(120u, 'f')) && files.over == overBy(build / std::string(120u, 'f')),
            "the longest of the files is the one named");
    require(filesOverflow({build / "a.txt"}, 100u).over == 0u, "short file names fit");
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

// The PATH a child gets from `path`: the same entries, without those in folders
// that hold Cygwin's runtime.
std::string leavingOutRuntimes(const std::string &path) {
    std::string kept;
    bool first = true;
    for (size_t start = 0;;) {
        const size_t end = path.find(';', start);
        const std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!cygwinRuntimeDir(dir)) {
            if (!first)
                kept += ';';
            kept += dir;
            first = false;
        }
        if (end == std::string::npos)
            break;
        start = end + 1u;
    }
    return kept;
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
    // Without the folders that hold a Cygwin or MSYS runtime: the launcher leaves those out.
    const std::string expected = extra + ";" + leavingOutRuntimes(path);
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
    // touch, not make_directory: an older CMake (3.28) makes a folder named "C:" in the working directory when
    // make_directory gets a path that starts with a drive letter, and the cleanup below then leaves it behind.
    const WindowsBuildTools built = windowsBuildTools(ChildEnvironment{extraToolDirs(), {}}, nullptr);
    require(built.ready(), "CMake and Ninja are found for the batch");
    const std::vector<std::string> command = withCompilerEnvironment(
        {pathUtf8(built.cmake.path), "-E", "touch", pathUtf8(folder / "made.txt")}, folder, environment);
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
// The last run's log is kept beside the next one: a log moves to X.previous.log,
// replacing the copy there. An empty or missing log moves nothing, and a move that
// fails is ignored.
void previousLog() {
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "dq8-launcher-previous-log";
    const std::filesystem::path log = folder / "dq8.log", previous = folder / "dq8.previous.log";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);
    const auto writeText = [](const std::filesystem::path &file, const std::string &text) {
        std::ofstream(file, std::ios::binary) << text;
    };
    const auto readText = [](const std::filesystem::path &file) {
        std::ifstream stream(file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    };
    const auto present = [](const std::filesystem::path &file) {
        std::error_code failure;
        return std::filesystem::exists(file, failure);
    };

    writeText(log, "first");
    keepPreviousLog(log);
    require(!present(log) && readText(previous) == "first", "a log is kept as the previous one");
    writeText(log, "second");
    keepPreviousLog(log);
    require(!present(log) && readText(previous) == "second", "and replaces the one before");
    writeText(log, "");
    keepPreviousLog(log);
    require(present(log) && readText(previous) == "second", "an empty log is left alone");
    std::filesystem::remove(log, ec);
    keepPreviousLog(log);
    require(!present(log) && readText(previous) == "second", "a missing log is left alone");
    // A folder where the previous log should go: the move fails, and the log stays.
    std::filesystem::remove(previous, ec);
    std::filesystem::create_directories(previous, ec);
    writeText(log, "third");
    keepPreviousLog(log);
    require(present(log), "a failed move is ignored, and the log stays");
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
// The HD art locator: a release names its upscaler in payload.json and gives its own Python and
// script; a checkout gives the system's Python, and an upscaler only where the developer put one.
// The game's reader (src/ui/hdart_job.cpp) must find every value, in a folder whose name is not ASCII.
void hdArtLocator() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path payloadDir = root / "payload", checkout = root / "checkout";
    for (const char *dir : {"source/tools/hdtex", "tools/python", "tools/cmake/bin", "tools/upscaler/models"})
        std::filesystem::create_directories(payloadDir / dir, ec);
    std::filesystem::create_directories(checkout, ec);
    std::ofstream(payloadDir / "source" / "setup.py") << "# setup";
    std::ofstream(payloadDir / "tools" / "python" / "python.exe") << "python";
    std::ofstream(payloadDir / "tools" / "upscaler" / "realesrgan-ncnn-vulkan.exe") << "upscaler";
    const auto manifest = [&](const std::string &upscaler) {
        std::ofstream(payloadDir / "payload.json", std::ios::trunc)
            << "{\"version\": \"v3\", \"platform\": \"test\", \"paths\": {\"source\": \"source\", \"fetch\": \"fetch\", "
               "\"deps\": \"deps\", \"python\": \"tools/python/python.exe\", \"cmake\": \"tools/cmake/bin\", "
               "\"ninja\": \"tools/ninja/bin\", \"pkgconf\": \"tools/pkgconf/bin/pkgconf\", \"recompiler\": \"\""
            << upscaler << "}, \"versions\": {}, \"fetched\": []}";
    };
    const std::string withUpscaler = ", \"upscaler\": \"tools/upscaler/realesrgan-ncnn-vulkan.exe\"";

    std::string error;
    manifest("");
    std::optional<Payload> payload = loadPayload(payloadDir, error);
    require(payload && payload->upscaler.empty() && payload->models.empty() && !payload->python.empty(),
            "a payload without an upscaler loads, with the HD art unavailable: " + error);
    manifest(withUpscaler);
    payload = loadPayload(payloadDir, error);
    require(payload && std::filesystem::is_regular_file(payload->upscaler, ec) &&
                std::filesystem::is_directory(payload->models, ec),
            "its upscaler, and the models folder beside it: " + error);
    std::filesystem::remove(payloadDir / "tools" / "upscaler" / "realesrgan-ncnn-vulkan.exe", ec);
    payload = loadPayload(payloadDir, error);
    require(payload && payload->upscaler.empty() && payload->models.empty(),
            "an upscaler the payload names but lacks is left out, and the payload still loads");
    std::ofstream(payloadDir / "tools" / "upscaler" / "realesrgan-ncnn-vulkan.exe") << "upscaler";

    // The locator beside the game's settings, in a folder whose name is not ASCII.
    const std::filesystem::path folder = unicodeFolder() / "hdart", settings = folder / "settings.ini";
    std::filesystem::remove_all(folder, ec);
    const auto locatorAt = [](const std::filesystem::path &settingsFile) {
        return dq8::hdart::locateTools(pathUtf8(settingsFile), "");
    };
    manifest(withUpscaler);
    payload = loadPayload(payloadDir, error);
    require(payload && writeHdArtTools(settings, &*payload, checkout, error) == HdArtTools::Written,
            "a release writes its locator: " + error);
    dq8::hdart::Tools tools = locatorAt(settings);
    require(tools.found && utf8Path(tools.file) == folder / "hdart-tools.txt",
            "the locator is beside settings.ini, where the game looks");
    require(utf8Path(tools.python) == payload->python &&
                utf8Path(tools.script) == payload->source / "tools" / "hdtex" / "gerar_pacote.py" &&
                utf8Path(tools.upscaler) == payload->upscaler && utf8Path(tools.models) == payload->models &&
                tools.version == "v3",
            "the release's Python, script, upscaler, models and version are read back");
#if defined(_WIN32)
    const std::filesystem::path runtime = checkout / "build" / "game" / "src" / "runtime";
    require(utf8Path(tools.moviesScript) == payload->source / "tools" / "hdmovies" / "gerar_filmes.py" &&
                utf8Path(tools.ffmpeg) == runtime / "ffmpeg.exe" &&
                utf8Path(tools.cleaner) == runtime / "dq8-movie-cleaner.exe",
            "the movie keys are read back: the release's movie script, and ffmpeg and the cleaner beside the game "
            "under the checkout");
#else
    require(tools.moviesScript.empty() && tools.ffmpeg.empty() && tools.cleaner.empty(),
            "the movie keys are written on Windows only");
#endif

    manifest("");
    payload = loadPayload(payloadDir, error);
    require(payload && writeHdArtTools(settings, &*payload, checkout, error) == HdArtTools::Written,
            "a release without an upscaler writes its locator too: " + error);
    tools = locatorAt(settings);
    require(tools.found && tools.upscaler.empty() && !tools.python.empty(),
            "with no upscaler named, and the Python still there");

    // A checkout without its own upscaler gets no locator at all.
    const std::filesystem::path fresh = folder / "fresh" / "settings.ini";
    require(writeHdArtTools(fresh, nullptr, checkout, error) == HdArtTools::NotConfigured &&
                !std::filesystem::exists(fresh.parent_path() / "hdart-tools.txt", ec),
            "a checkout without its own upscaler writes nothing");

    // With one, the checkout's locator takes the system's Python, when this machine has one.
#if defined(_WIN32)
    const char *pythonName = "python.exe", *upscalerName = "realesrgan-ncnn-vulkan.exe";
#else
    const char *pythonName = "python3", *upscalerName = "realesrgan-ncnn-vulkan";
#endif
    std::filesystem::create_directories(checkout / "tools" / "upscaler", ec);
    std::ofstream(checkout / "tools" / "upscaler" / upscalerName) << "upscaler";
    const std::filesystem::path python = findProgram(pythonName, joinedPath(extraToolDirs()));
    const HdArtTools result = writeHdArtTools(fresh, nullptr, checkout, error);
    if (python.empty()) {
        require(result == HdArtTools::NotConfigured, "no system Python on the search path, so nothing is written");
    } else {
        require(result == HdArtTools::Written, "a checkout with its upscaler and a system Python writes: " + error);
        tools = locatorAt(fresh);
        require(tools.found && utf8Path(tools.python) == python &&
                    utf8Path(tools.upscaler) == checkout / "tools" / "upscaler" / upscalerName &&
                    utf8Path(tools.models) == checkout / "tools" / "upscaler" / "models" &&
                    utf8Path(tools.script) == checkout / "tools" / "hdtex" / "gerar_pacote.py" && tools.version.empty(),
                "the system's Python, and the checkout's upscaler, models and script");
#if defined(_WIN32)
        require(utf8Path(tools.moviesScript) == checkout / "tools" / "hdmovies" / "gerar_filmes.py" &&
                    utf8Path(tools.ffmpeg) == checkout / "build" / "game" / "src" / "runtime" / "ffmpeg.exe" &&
                    utf8Path(tools.cleaner) == checkout / "build" / "game" / "src" / "runtime" / "dq8-movie-cleaner.exe",
                "the checkout's movie script, and ffmpeg and cleaner beside the game");
#endif
    }
    std::filesystem::remove_all(root, ec);
    // The folder's parent is created with it, so the parent goes too.
    std::filesystem::remove_all(unicodeFolder(), ec);
}

// Sets an environment variable for this process, in SDL's copy and in the C runtime's, which std::getenv reads.
// An empty value unsets it.
void setVariable(const char *name, const std::string &value) {
    value.empty() ? SDL_unsetenv_unsafe(name) : SDL_setenv_unsafe(name, value.c_str(), 1);
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    value.empty() ? unsetenv(name) : setenv(name, value.c_str(), 1);
#endif
}

// The variable's value, or nothing when it is not set.
std::optional<std::string> environmentValue(const char *name) {
    const char *value = SDL_getenv_unsafe(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
}

// A release for the AppImage tests, under root/payload: a source tree, Python with Pillow, the upscaler and its models,
// as payload.json names them. Written again on each call, so a second call is a newer release. The caller clears root.
Payload testPayload(const std::filesystem::path &root, const std::string &version) {
    const std::filesystem::path payloadDir = root / "payload";
    std::error_code ec;
    for (const char *dir : {"source/tools/hdtex", "fetch", "deps/lib/pkgconfig", "tools/python/bin",
                            "tools/python/lib/python3.12/site-packages/PIL", "tools/cmake/bin", "tools/ninja/bin",
                            "tools/pkgconf/bin", "tools/upscaler/models"})
        std::filesystem::create_directories(payloadDir / dir, ec);
    std::ofstream(payloadDir / "source" / "setup.py") << "# setup";
    std::ofstream(payloadDir / "source" / "tools" / "hdtex" / "gerar_pacote.py") << "# script";
    std::ofstream(payloadDir / "tools" / "python" / "bin" / "python3") << "python";
    std::ofstream(payloadDir / "tools" / "python" / "lib" / "python3.12" / "site-packages" / "PIL" / "__init__.py")
        << "# Pillow";
    std::ofstream(payloadDir / "tools" / "upscaler" / "realesrgan-ncnn-vulkan") << "upscaler";
    std::ofstream(payloadDir / "tools" / "upscaler" / "models" / "realesrgan-x4plus.bin") << "model";
    std::ofstream(payloadDir / "tools" / "upscaler" / "models" / "realesrgan-x4plus.param") << "model";
    std::ofstream(payloadDir / "payload.json", std::ios::trunc)
        << "{\"version\": \"" + version + "\", \"platform\": \"test\", \"paths\": {\"source\": \"source\", "
           "\"fetch\": \"fetch\", \"deps\": \"deps\", \"python\": \"tools/python/bin/python3\", "
           "\"cmake\": \"tools/cmake/bin\", \"ninja\": \"tools/ninja/bin\", \"pkgconf\": \"tools/pkgconf/bin/pkgconf\", "
           "\"recompiler\": \"\", \"upscaler\": \"tools/upscaler/realesrgan-ncnn-vulkan\"}, \"versions\": {}, "
           "\"fetched\": []}";
    std::string error;
    const std::optional<Payload> payload = loadPayload(payloadDir, error);
    require(payload && !payload->upscaler.empty(), "the test payload loads with its upscaler: " + error);
    return *payload;
}

// Writes a file, and the folders it sits in.
void writeFile(const std::filesystem::path &file, const std::string &text) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

// A file's text; empty when it cannot be read.
std::string fileText(const std::filesystem::path &file) {
    std::ifstream stream(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
}

bool fileExists(const std::filesystem::path &file) {
    std::error_code ec;
    return std::filesystem::exists(file, ec);
}

// Runs the pipeline to its end, or for a minute at most.
void finishPipeline(Pipeline &pipeline) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (pipeline.running() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    require(!pipeline.running(), "the pipeline finishes");
}

// The rule a moved disc's build is reused by (reusableBuild): the same release and workspace, the disc's path the only
// change, and the game and its ELF still there. Nothing is reused on macOS, and on Windows only where the processor has
// AVX2.
void movedDiscBuild() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-moved-build";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "games";
    const BuiltFrom built{workspace, "v1", root / "old" / "DQ8.iso"};
    const BuiltFrom moved{workspace, "v1", root / "new" / "DQ8.iso"};
    writeFile(gamePath(repo), "game");
    writeFile(extractedDisc(workspace) / "SLUS_212.07", "elf");
    markBuilt(repo, built);
#if defined(__APPLE__)
    require(!reusableBuild(repo, moved, true, true), "nothing is reused on macOS");
#else
    require(reusableBuild(repo, moved, true, true), "a build whose disc moved stands for the disc");
#if defined(_WIN32)
    require(!reusableBuild(repo, moved, true, false), "on Windows, only where the processor runs AVX2");
#endif
#endif
    require(!reusableBuild(repo, built, true, true), "the same disc is built again, not reused");
    require(!reusableBuild(repo, moved, false, true), "a checkout reuses nothing");
    require(!reusableBuild(repo, {workspace, "v2", moved.disc}, true, true), "another release is not reused");
    require(!reusableBuild(repo, {root / "elsewhere", "v1", moved.disc}, true, true), "nor another workspace's build");
    // The marker holds the build's three lines, and only the disc's line may differ from this build's.
    std::ofstream(builtMarkerPath(repo), std::ios::binary | std::ios::app) << "extra\n";
    require(!reusableBuild(repo, moved, true, true), "a marker with another line is not reused");
    markBuilt(repo, built);
    std::filesystem::remove(gamePath(repo), ec);
    require(!reusableBuild(repo, moved, true, true), "a build whose game is missing is not reused");
    writeFile(gamePath(repo), "game");
    std::filesystem::remove(extractedDisc(workspace) / "SLUS_212.07", ec);
    require(!reusableBuild(repo, moved, true, true), "nor one whose extracted program is missing");
    std::filesystem::remove_all(root, ec);
}

// A disc moved to another folder, with the same bytes, runs none of the steps after its copy: the marker then names
// the new path, and no command starts. A disc with other bytes is refused at its check, and the marker keeps the
// build's own disc.
void movedDiscRun() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-moved-run";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v1");
    const std::filesystem::path repo = root / "repo", workspace = root / "games";
    const std::filesystem::path oldDisc = root / "old" / "DQ8.iso", newDisc = root / "new" / "DQ8.iso",
                                otherDisc = root / "other" / "DQ8.iso";
    const std::string image = "the disc's bytes\n", different = "other bytes\n";
    writeFile(oldDisc, image);
    writeFile(newDisc, image);
    writeFile(otherDisc, different);
    // The release's hashes: the disc is checked by its hash, and no file is listed for the extraction to copy.
    writeFile(payload.source / "config" / "SLUS_212.07" / "hashes.json",
              R"({"iso": {"sha256": ")" + sha(image) + R"("}, "files": {}})");
    writeFile(gamePath(repo), "game");
    writeFile(extractedDisc(workspace) / "SLUS_212.07", "elf");
    markBuilt(repo, {workspace, payload.version, oldDisc});
    const BuiltFrom movedFrom{workspace, payload.version, newDisc};
    if (!reusableBuild(repo, movedFrom, true, hostHasAvx2())) {
        std::puts("SKIP: the moved disc's run, since this host does not reuse a build");
        std::filesystem::remove_all(root, ec);
        return;
    }

    const auto runTo = [&](Pipeline &pipeline, const std::filesystem::path &disc) {
        PipelineOptions options;
        options.repo = repo;
        options.disc = disc;
        options.workspace = workspace;
        options.payload = payload;
        pipeline.start(options, ChildEnvironment{});
        finishPipeline(pipeline);
    };
    const auto statusOf = [](const Pipeline &pipeline, Stage stage) {
        return pipeline.stages()[static_cast<size_t>(stage)].status;
    };

    Pipeline moved;
    runTo(moved, newDisc);
    require(moved.succeeded(), "a disc moved with the same bytes is built at once: " + moved.error());
    for (const Stage stage : {Stage::ExtractDisc, Stage::UnpackSource, Stage::BuildRecompiler, Stage::TranslateGame,
                              Stage::ConfigureGame, Stage::CompileGame})
        require(statusOf(moved, stage) == StageState::Status::Skipped,
                std::string("no step runs again: ") + stageTitle(stage));
    for (const std::string &text : moved.log(1000))
        require(text.rfind("$ ", 0) != 0u, "no command starts for a moved disc: " + text);
    require(launcherBuilt(repo, movedFrom), "the marker names the moved disc");
    require(fileExists(logsFolder(workspace, true) / "launcher.log") && !fileExists(workspace / "launcher.log"),
            "the pipeline's log is in the logs folder");

    // A file the extraction has to copy again is not there to play: when the copy fails, no marker stays, not even the
    // one that names the older disc.
    writeFile(payload.source / "config" / "SLUS_212.07" / "hashes.json",
              R"({"iso": {"sha256": ")" + sha(image) + R"("}, "files": {"DATA.DAT": {"size": 9, "sha256": "00"}}})");
    markBuilt(repo, {workspace, payload.version, oldDisc});
    Pipeline cut;
    runTo(cut, newDisc);
    require(!cut.succeeded() && !fileExists(builtMarkerPath(repo)), "a copy that fails leaves nothing to play");
    writeFile(payload.source / "config" / "SLUS_212.07" / "hashes.json",
              R"({"iso": {"sha256": ")" + sha(image) + R"("}, "files": {}})");

    // The build's own disc is back in the marker, and a disc with other bytes at its path fails the check first.
    markBuilt(repo, {workspace, payload.version, oldDisc});
    Pipeline wrong;
    runTo(wrong, otherDisc);
    require(statusOf(wrong, Stage::CheckDisc) == StageState::Status::Failed && !wrong.succeeded(),
            "a disc with other bytes fails its check: " + wrong.error());
    require(launcherBuilt(repo, {workspace, payload.version, oldDisc}) &&
                !launcherBuilt(repo, {workspace, payload.version, otherDisc}),
            "and the marker keeps the build's own disc");
    std::filesystem::remove_all(root, ec);
}

// A checkout keeps its logs where they always were, the workspace; a payload's go to workspace/logs.
void logFolders() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-log-folders";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path workspace = root / "games", repo = root / "repo";
    require(logsFolder(workspace, false) == workspace, "a checkout's logs stay in the workspace");
    require(logsFolder(workspace, true) == workspace / "logs", "a payload's logs go to workspace/logs");
    // A checkout's pipeline, refused at its disc check, writes its launcher.log in the workspace and no logs folder.
    writeFile(repo / "config" / "SLUS_212.07" / "hashes.json", R"({"iso": {"sha256": "00"}, "files": {}})");
    writeFile(root / "DQ8.iso", "not the disc");
    Pipeline pipeline;
    PipelineOptions options;
    options.repo = repo;
    options.disc = root / "DQ8.iso";
    options.workspace = workspace;
    pipeline.start(options, ChildEnvironment{});
    finishPipeline(pipeline);
    require(fileExists(workspace / "launcher.log") && !fileExists(workspace / "logs"),
            "a checkout's launcher.log stays in the workspace");
    std::filesystem::remove_all(root, ec);
}

// An older launcher's logs in the workspace's root move into logs, and the mods folders it left go when they are empty.
// A checkout's workspace is never touched: its repository has no owner marker.
void oldLogsMoved() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-old-logs";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "games";
    writeFile(repo / ".dq8recomp-unpacked", "owner");
    writeFile(workspace / "dq8.log", "game log");
    writeFile(workspace / "launcher.log", "launcher log");
    writeFile(workspace / "launcher-step.bat", "step");
    std::filesystem::create_directories(workspace / "mods" / "movies", ec);
    const std::string summary = tidyWorkspace(workspace, repo);
    require(!summary.empty(), "a payload's workspace is tidied");
    require(fileText(workspace / "logs" / "dq8.log") == "game log" && !fileExists(workspace / "dq8.log") &&
                fileText(workspace / "logs" / "launcher.log") == "launcher log" &&
                fileExists(workspace / "logs" / "launcher-step.bat") && !fileExists(workspace / "launcher.log"),
            "the older logs in the root move into logs: " + summary);
    require(!fileExists(workspace / "mods"), "and the empty mods folders go");

    const std::filesystem::path checkoutGames = root / "checkout-games", checkoutRepo = root / "checkout";
    writeFile(checkoutGames / "dq8.log", "kept");
    require(tidyWorkspace(checkoutGames, checkoutRepo).empty() && fileText(checkoutGames / "dq8.log") == "kept" &&
                !fileExists(checkoutGames / "logs"),
            "a checkout's workspace is never touched");
    std::filesystem::remove_all(root, ec);
}

// Clearing a finished build keeps its launcher-built.txt and the game, so the build still plays. What a build makes
// again goes, the stamps among it.
void buildKeptAfterClearing() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-cleared-build";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "games";
    const BuiltFrom from{workspace, "v1", root / "DQ8.iso"};
    writeFile(repo / ".dq8recomp-unpacked", "owner");
    writeFile(gamePath(repo), "game");
    writeFile(extractedDisc(workspace) / "SLUS_212.07", "elf");
    writeFile(repo / "build" / "game" / "CMakeCache.txt", "cache");
    writeFile(repo / "build" / "game" / "CMakeFiles" / "dq8.dir" / "main.obj", "object");
    writeFile(repo / "build" / "generated" / "launcher-translated.txt", "stamp");
    writeFile(repo / "build" / "generated" / "SLUS_212.07" / "FUN_1.cpp", "code");
    markBuilt(repo, from);
    const CleanResult result = cleanBuild(repo);
    require(launcherBuilt(repo, from) && fileExists(builtMarkerPath(repo)),
            "launcher-built.txt stays after the clearing, and the build still plays");
#if defined(__APPLE__)
    require(fileExists(repo / "build" / "game" / "CMakeCache.txt"), "a macOS build is not cleared");
#else
    require(result.failures.empty() && result.files > 0u && fileExists(gamePath(repo)) &&
                !fileExists(repo / "build" / "game" / "CMakeCache.txt") &&
                !fileExists(repo / "build" / "generated" / "launcher-translated.txt") &&
                !fileExists(repo / "build" / "game" / "CMakeFiles" / "dq8.dir" / "main.obj"),
            "the stamps, the generated sources and the objects go, the game stays");
#endif
    std::filesystem::remove_all(root, ec);
}

// --play of a checkout writes the game's log where it always went: the workspace's dq8.log, with no logs folder. The
// game file here is not a program, so the game does not start, but its log is made before it is started.
void playLogsWhereTheyWere(const std::string &launcherExe) {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-play-logs";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path repo = root / "repo", workspace = root / "workspace", disc = root / "DQ8.iso";
    writeFile(repo / "setup.py", "");
    writeFile(repo / "config" / "SLUS_212.07" / "hashes.json", "{}");
    writeFile(gamePath(repo), "game");
    writeFile(extractedDisc(workspace) / "SLUS_212.07", "elf");
    writeFile(disc, "disc");
    markBuilt(repo, {workspace, "", disc});
    const std::vector<std::string> command = {launcherExe, "--repo",  pathUtf8(repo), "--workspace",
                                              pathUtf8(workspace), "--play", "--disc", pathUtf8(disc)};
    std::string error, out;
    const std::atomic<bool> never{false};
    const int code = runProcess(command, ChildEnvironment{},
                                [&](const std::string &line) { out += line + "\n"; }, never, error);
    require(code >= 0, "the launcher runs: " + error);
    require(fileExists(workspace / "dq8.log") && !fileExists(workspace / "logs" / "dq8.log"),
            "a checkout's game log stays in the workspace: " + out);
    std::filesystem::remove_all(root, ec);
}

// Every file under root with its text, by its path.
std::map<std::string, std::string> filesUnder(const std::filesystem::path &root) {
    std::map<std::string, std::string> files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec))
            files[pathUtf8(it->path().lexically_relative(root))] = fileText(it->path());
    return files;
}

// A release as Quiver and RecompLauncher install it, over an older one that left the layout of its time: the launcher
// beside its payload, and recompdata beside both. --prepare, run as often as a front end likes, clears the build, moves
// the logs and never touches the player's files; --play writes its log in logs and clears nothing.
void frontEndRelease(const std::string &launcherExe) {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-front-end-release";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v1"); // root/payload
    const std::filesystem::path launcher = root / utf8Path(launcherExe).filename();
    std::filesystem::copy_file(utf8Path(launcherExe), launcher, ec);
    require(!ec, "the launcher is copied beside its payload: " + ec.message());
    const std::filesystem::path data = root / "recompdata", repo = unpackedSource(data), disc = root / "DQ8.iso";
    const std::filesystem::path game = repo / "build" / "game", extracted = extractedDisc(data);
    const std::filesystem::path object = game / "CMakeFiles" / "dq8.dir" / "main.obj";

    // The player's files, and the two stray folders of saves some installs have beside the launcher.
    writeFile(extracted / "SLUS_212.07", "elf");
    writeFile(extracted / "mc0" / "BASLUS-21207dq8_0" / "save", "save 0");
    writeFile(extracted / "mc1" / "BASLUS-21207dq8_0" / "save", "save 1");
    writeFile(extracted / "mods" / "textures" / "itens" / "0123456789abcdef.png", "art");
    writeFile(extracted / "mods" / "movies" / "P01.mp4", "movie");
    writeFile(data / "mods" / "movies" / "MINE.mp4", "the player's own movie");
    writeFile(data / "settings.ini", "[display]\nscale = 4\n");
    writeFile(root / "mc0" / "save", "stray");
    const auto players = [&] {
        auto files = filesUnder(extracted);
        for (const auto &[name, text] : filesUnder(data / "mods"))
            files["older mods/" + name] = text;
        files["settings.ini"] = fileText(data / "settings.ini");
        files["stray save"] = fileText(root / "mc0" / "save");
        return files;
    };
    const auto before = players();
    // The older release's finished build and its logs in the root.
    writeFile(repo / ".dq8recomp-unpacked", "owner");
    writeFile(repo / "setup.py", "");
    writeFile(gamePath(repo), "game");
    writeFile(game / "CMakeCache.txt", "cache");
    writeFile(object, "object");
    writeFile(repo / "build" / "generated" / "SLUS_212.07" / "FUN_1.cpp", "code");
    writeFile(data / "dq8.log", "older game log");
    markBuilt(repo, {data, payload.version, disc});

    std::string out;
    const auto run = [&](const char *mode) {
        std::string error;
        const std::atomic<bool> never{false};
        out.clear();
        const int code = runProcess({pathUtf8(launcher), mode, "--disc=" + pathUtf8(disc),
                                     "--workspace=" + pathUtf8(data)}, ChildEnvironment{},
                                    [&](const std::string &line) { out += line + "\n"; }, never, error);
        require(code >= 0, "the launcher runs: " + error);
        return code;
    };
    // --play first: it opens the game's log in logs, keeps the older one beside it, and leaves the build's files.
    run("--play");
    require(fileExists(data / "logs" / "dq8.log") && !fileExists(data / "dq8.log") &&
                fileText(data / "logs" / "dq8.previous.log") == "older game log",
            "--play keeps the older log and writes its own in logs: " + out);
    require(fileExists(object), "--play clears nothing");
#if defined(_WIN32)
    {
        // A generator at work holds its folder's lock: the build's files wait for the next --prepare.
        const std::filesystem::path lockPath = extracted / "mods" / "movies" / "_trabalho" / "trava.lock";
        writeFile(lockPath, "x");
        const HANDLE lock = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        OVERLAPPED start{};
        require(lock != INVALID_HANDLE_VALUE &&
                    LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &start),
                "the test holds the generator's lock");
        require(run("--prepare") == 0 && fileExists(object), "nothing is cleared while movies are being made: " + out);
        CloseHandle(lock);
        std::filesystem::remove_all(lockPath.parent_path(), ec);
    }
#endif
    std::map<std::string, std::string> settled;
    for (int time = 1; time <= 3; ++time) {
        require(run("--prepare") == 0 && out.find("progress 1 Already built") != std::string::npos,
                "--prepare finds the build, time " + std::to_string(time) + ": " + out);
        require(launcherBuilt(repo, {data, payload.version, disc}), "the front end's done file stays");
#if !defined(__APPLE__)
        require(!fileExists(object) && !fileExists(repo / "build" / "generated"), "the build's files are cleared");
#endif
        const auto now = filesUnder(repo);
        require(time == 1 || now == settled, "and --prepare again changes nothing");
        settled = now;
    }
    require(players() == before, "saves, settings, art and movies are as they were");
    // A file where a mods folder goes does not stop the game: it starts as it did, and its log is made.
    std::filesystem::remove_all(extracted / "mods" / "textures", ec);
    writeFile(extracted / "mods" / "textures", "a file");
    std::filesystem::remove(data / "logs" / "dq8.log", ec);
    run("--play");
    require(fileExists(data / "logs" / "dq8.log"), "a mods folder that cannot be made does not stop --play: " + out);
    std::filesystem::remove_all(root, ec);
}

// An AppImage's release copies its HD art tools beside the unpacked source, and its locator names the copies: the
// payload sits in the AppImage's mount, which goes away when the launcher closes. Without an AppImage nothing is
// copied, and the locator names the payload, as before.
void hdArtAppImageCopies() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart-copies";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path payloadDir = root / "payload", games = root / "games";
    const Payload payload = testPayload(root, "v4");

    // APPIMAGE marks the run; the test sets it, and puts back what was there.
    const char *oldAppImage = SDL_getenv_unsafe("APPIMAGE");
    const std::optional<std::string> saved = oldAppImage ? std::optional<std::string>(oldAppImage) : std::nullopt;
    std::string error;
    const auto locatorAt = [](const std::filesystem::path &settingsFile) {
        return dq8::hdart::locateTools(pathUtf8(settingsFile), "");
    };

    // Not an AppImage: nothing is copied, and the locator names the payload's own tools.
    SDL_unsetenv_unsafe("APPIMAGE");
    const std::filesystem::path plainRepo = games / "plain" / "DQ8Recomp-source";
    const std::filesystem::path plainSettings = root / "plain" / "settings.ini";
    require(unpackPayload(payload, plainRepo, {}, error) == Unpacked::Copied, "a plain unpack copies: " + error);
    require(!std::filesystem::exists(hdArtToolsFolder(plainRepo), ec), "without an AppImage nothing is copied");
    require(writeHdArtTools(plainSettings, &payload, {}, error, plainRepo) == HdArtTools::Written,
            "without an AppImage the locator is written: " + error);
    dq8::hdart::Tools tools = locatorAt(plainSettings);
    require(tools.found && utf8Path(tools.python) == payload.python && utf8Path(tools.upscaler) == payload.upscaler &&
                utf8Path(tools.models) == payload.models,
            "and it names the payload's own Python, upscaler and models");
#if defined(_WIN32)
    require(utf8Path(tools.moviesScript) == payload.source / "tools" / "hdmovies" / "gerar_filmes.py" &&
                utf8Path(tools.ffmpeg) == plainRepo / "build" / "game" / "src" / "runtime" / "ffmpeg.exe",
            "and the payload's movie script, with ffmpeg beside the game in the unpacked source");
#endif

    // An AppImage: the tools are copied beside the unpacked source, and the locator names the copies.
    SDL_setenv_unsafe("APPIMAGE", "dq8-test.AppImage", 1);
    const std::filesystem::path repo = games / "appimage" / "DQ8Recomp-source", copies = hdArtToolsFolder(repo);
    const std::filesystem::path appSettings = root / "appimage" / "settings.ini";
    const std::filesystem::path copiedPython = copies / "python" / "bin" / "python3";
    const std::filesystem::path copiedUpscaler = copies / "upscaler" / "realesrgan-ncnn-vulkan";
    require(writeHdArtTools(appSettings, &payload, {}, error, repo) == HdArtTools::NotConfigured &&
                !std::filesystem::exists(appSettings.parent_path() / "hdart-tools.txt", ec),
            "before the unpack there are no copies to name, so no locator is written");
    require(unpackPayload(payload, repo, {}, error) == Unpacked::Copied,
            "an AppImage's unpack copies the tools: " + error);
    require(std::filesystem::is_regular_file(copiedPython, ec) &&
                std::filesystem::is_regular_file(copies / "python" / "lib" / "python3.12" / "site-packages" / "PIL" /
                                                     "__init__.py",
                                                 ec) &&
                std::filesystem::is_regular_file(copiedUpscaler, ec) &&
                std::filesystem::is_regular_file(copies / "upscaler" / "models" / "realesrgan-x4plus.bin", ec),
            "the Python with its packages, the upscaler and its models are copied");
    require(unpackPayload(payload, repo, {}, error) == Unpacked::AlreadyThere,
            "with the copies there, the same version is not copied again");

    // Copies gone, as in a build made outside an AppImage: only they are copied again, and the source keeps its times.
    const std::filesystem::path setup = repo / "setup.py";
    const auto setupTime = std::filesystem::last_write_time(setup, ec);
    std::filesystem::remove_all(copies, ec);
    require(unpackPayload(payload, repo, {}, error) == Unpacked::Copied &&
                std::filesystem::is_regular_file(copiedPython, ec) &&
                std::filesystem::last_write_time(setup, ec) == setupTime,
            "without its copies, the tools are copied alone, and the source is not copied again: " + error);

    require(writeHdArtTools(appSettings, &payload, {}, error, repo) == HdArtTools::Written,
            "an AppImage's locator is written: " + error);
    tools = locatorAt(appSettings);
    require(tools.found && utf8Path(tools.python) == copiedPython && utf8Path(tools.upscaler) == copiedUpscaler &&
                utf8Path(tools.models) == copies / "upscaler" / "models" &&
                utf8Path(tools.script) == repo / "tools" / "hdtex" / "gerar_pacote.py" && tools.version == "v4",
            "the locator names the copies, and the script in the unpacked source");
#if defined(_WIN32)
    require(utf8Path(tools.moviesScript) == repo / "tools" / "hdmovies" / "gerar_filmes.py" &&
                utf8Path(tools.ffmpeg) == repo / "build" / "game" / "src" / "runtime" / "ffmpeg.exe",
            "the movie script and ffmpeg are named in the unpacked source, not in the AppImage");
#endif

    // The payload goes, as the AppImage's mount does when the launcher closes: each path the locator names stays.
    std::filesystem::remove_all(payloadDir, ec);
    require(std::filesystem::is_regular_file(utf8Path(tools.python), ec) &&
                std::filesystem::is_regular_file(utf8Path(tools.upscaler), ec) &&
                std::filesystem::is_directory(utf8Path(tools.models), ec) &&
                std::filesystem::is_regular_file(utf8Path(tools.script), ec),
            "with the payload gone, every path the locator names is still there");

    if (saved)
        SDL_setenv_unsafe("APPIMAGE", saved->c_str(), 1);
    else
        SDL_unsetenv_unsafe("APPIMAGE");
    std::filesystem::remove_all(root, ec);
}

// Item 5: a failed copy of the HD art tools leaves the unpack done, a cancel stops the copy, and the next unpack copies
// them. The tools are optional, so their failure does not fail the unpack.
void hdArtCopyOptional() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart-optional";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v5");
    const std::optional<std::string> savedAppImage = environmentValue("APPIMAGE");
    setVariable("APPIMAGE", "dq8-test.AppImage");
    const std::filesystem::path repo = root / "games" / "DQ8Recomp-source", copies = hdArtToolsFolder(repo);
    std::string error, problem;
    // Once Python is copied, a folder where the upscaler's program goes makes that copy fail.
    const auto block = [&](uint64_t, uint64_t) {
        if (std::filesystem::exists(copies / "python", ec))
            std::filesystem::create_directories(copies / "upscaler" / "realesrgan-ncnn-vulkan", ec);
        return true;
    };
    require(unpackPayload(payload, repo, block, error, &problem) == Unpacked::Copied && !problem.empty() &&
                !std::filesystem::exists(copies, ec) && std::filesystem::exists(repo / "setup.py", ec),
            "a failed copy of the HD art tools leaves the unpack done, and no half copy");
    // Once Python is copied, the copy is cancelled.
    const auto cancel = [&](uint64_t, uint64_t) { return !std::filesystem::exists(copies / "python", ec); };
    require(unpackPayload(payload, repo, cancel, error) == Unpacked::Failed && !std::filesystem::exists(copies, ec),
            "a cancel stops the copy");
    require(unpackPayload(payload, repo, {}, error) == Unpacked::Copied && hdArtCopies(payload, repo).ready,
            "and the next unpack copies the tools: " + error);
    setVariable("APPIMAGE", savedAppImage.value_or(""));
    std::filesystem::remove_all(root, ec);
}

#if defined(__linux__)
// Item 3: an update waits for a generator that runs from the copies, and removes nothing under it.
void hdArtGeneratorInUse() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart-running";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v5");
    const std::optional<std::string> savedAppImage = environmentValue("APPIMAGE");
    setVariable("APPIMAGE", "dq8-test.AppImage");
    const std::filesystem::path repo = root / "games" / "DQ8Recomp-source", copies = hdArtToolsFolder(repo);
    std::string error;
    require(unpackPayload(payload, repo, {}, error) == Unpacked::Copied, "the v5 unpack copies: " + error);
    // A stand-in generator: a program in the copies that waits for a line on its input, as a generator waits for work.
    const std::filesystem::path program = copies / "python" / "bin" / "python3";
    std::ofstream(program, std::ios::trunc) << "#!/bin/sh\nread line\n";
    std::filesystem::permissions(program, std::filesystem::perms::owner_exec, std::filesystem::perm_options::add, ec);
    const std::string programPath = pathUtf8(program);
    const char *argv[] = {programPath.c_str(), nullptr};
    SDL_Process *running = SDL_CreateProcess(argv, true); // its stdin pipe keeps it waiting
    const bool found = running && processRunningFrom(copies) != 0;
    const Payload next = testPayload(root, "v6");
    const bool refused = unpackPayload(next, repo, {}, error) == Unpacked::Failed &&
                         std::filesystem::is_regular_file(program, ec) &&
                         std::filesystem::is_regular_file(repo / "setup.py", ec);
    // The stand-in ends before any check can stop the test, so no process is left behind.
    if (running) {
        SDL_KillProcess(running, true);
        SDL_WaitProcess(running, true, nullptr);
        SDL_DestroyProcess(running);
    }
    require(found, "the running generator is found");
    require(refused, "an update waits for it, and removes nothing: " + error);
    require(unpackPayload(next, repo, {}, error) == Unpacked::Copied, "then it updates: " + error);
    setVariable("APPIMAGE", savedAppImage.value_or(""));
    std::filesystem::remove_all(root, ec);
}
#endif

#if defined(_WIN32)
// A reader that holds the locator open for a moment, as a virus scanner or the search indexer may, does not stop the
// locator from being replaced: the rename waits out the sharing violation, and the new locator is read back.
void hdArtLocatorHeldByReader() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart-held";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v5");
    const std::filesystem::path settings = root / "settings" / "settings.ini";
    std::string error;
    require(writeHdArtTools(settings, &payload, root / "checkout", error) == HdArtTools::Written,
            "the locator is written: " + error);
    // The reader has one of the two files of the rename open, with no share-delete: the new file, which gives a sharing
    // violation, or the locator itself, which gives access denied. Writes are still allowed, as a scanner's reads are.
    for (const auto &[name, version] : {std::pair{"hdart-tools.txt.tmp", "v6"}, std::pair{"hdart-tools.txt", "v7"}}) {
        const std::filesystem::path held = root / "settings" / name;
        const HANDLE reader = CreateFileW(held.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(reader != INVALID_HANDLE_VALUE, std::string("the test holds ") + name + " open");
        std::thread release([reader] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CloseHandle(reader);
        });
        Payload next = payload;
        next.version = version;
        const HdArtTools result = writeHdArtTools(settings, &next, root / "checkout", error);
        release.join();
        require(result == HdArtTools::Written, std::string("the locator is replaced with ") + name + " held: " + error);
        const dq8::hdart::Tools tools = dq8::hdart::locateTools(pathUtf8(settings), "");
        require(tools.found && tools.version == version, "the new locator is read back");
    }
    std::filesystem::remove_all(root, ec);
}
#endif

// Items 1, 4 and 5 in the window's own code, with no window: the locator follows the folder in use, the HD art check
// mark counts the folder with the page closed, and a built game plays without the HD art tools.
void launcherHdArtState() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart-window";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v5");
    // The window reads and writes its settings and launcher.ini: they go to this test's folder, not the player's.
    const std::optional<std::string> savedAppImage = environmentValue("APPIMAGE"),
                                     savedSettings = environmentValue("DQ8_SETTINGS_FILE"),
                                     savedData = environmentValue("RECOMPLAUNCHER_DATA");
    setVariable("APPIMAGE", "dq8-test.AppImage");
    setVariable("DQ8_SETTINGS_FILE", pathUtf8(root / "settings.ini"));
    setVariable("RECOMPLAUNCHER_DATA", pathUtf8(root / "data"));
    const std::filesystem::path a = root / "a", b = root / "b", disc = root / "DQ8.iso";
    std::string error;
    for (const auto &ws : {a, b})
        require(unpackPayload(payload, unpackedSource(ws), {}, error) == Unpacked::Copied,
                "the unpack copies: " + error);
    std::filesystem::create_directories(gamePath(unpackedSource(a)).parent_path(), ec);
    std::filesystem::create_directories(extractedDisc(a), ec);
    std::ofstream(gamePath(unpackedSource(a))) << "game";
    std::ofstream(extractedDisc(a) / "SLUS_212.07") << "elf";
    markBuilt(unpackedSource(a), {a, payload.version, disc});
    LauncherConfig overrides;
    overrides.workspace = pathUtf8(a);
    overrides.disc = pathUtf8(disc);
    std::filesystem::remove_all(hdArtToolsFolder(unpackedSource(a)), ec);
    {
        LauncherApp app({}, payload, nullptr, overrides);
        require(app.buildFinished(), "a built game plays without the HD art tools");
    }
    require(installHdArtTools(payload, unpackedSource(a), {}, error), "the tools are copied on their own: " + error);
    const auto python = [&] {
        return utf8Path(dq8::hdart::locateTools(pathUtf8(root / "settings.ini"), "").python);
    };
    {
        LauncherApp app({}, payload, nullptr, overrides);
        require(python() == hdArtCopies(payload, unpackedSource(a)).python, "the locator names a's copies");
        app.setWorkspace(pathUtf8(b));
        require(python() == hdArtCopies(payload, unpackedSource(b)).python, "another folder rewrites it at once");
        const std::filesystem::path group = extractedDisc(b) / "mods" / "textures" / "icons";
        std::filesystem::create_directories(group, ec);
        std::ofstream(group / "0123456789abcdef.png") << "png";
        double now = 0.0;
        app.update(now); // the HD art page is not open
        require(app.pageDone(Page::HdArt), "the check mark does not wait for the page to be opened");
        // A job that finishes with another page open: the folder is counted with no HD art page shown. The folder is
        // new, so it is counted at once; then the generator writes its images and its status, which the job reads
        // about once a second, on its own thread.
        const std::filesystem::path other = root / "c";
        const std::filesystem::path otherPackage = extractedDisc(other) / "mods" / "textures";
        app.setWorkspace(pathUtf8(other));
        app.setPage(Page::Play);
        now += 10.0;
        app.update(now);
        require(!app.pageDone(Page::HdArt), "an empty folder with no job is not installed");
        std::filesystem::create_directories(otherPackage / "icons", ec);
        std::ofstream(otherPackage / "icons" / "0123456789abcdef.png") << "png";
        std::filesystem::create_directories(otherPackage / "_trabalho", ec);
        std::ofstream(otherPackage / "_trabalho" / "status.txt", std::ios::binary | std::ios::trunc)
            << "version=1\nrecipe=3\nid=4\nstate=done\n";
        // Each frame is three seconds after the last, so the count's two-second interval never holds the change back.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!app.pageDone(Page::HdArt) && std::chrono::steady_clock::now() < until) {
            now += 3.0;
            app.update(now);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        require(app.pageDone(Page::HdArt), "a job that finishes with another page open is counted");
    }
    setVariable("APPIMAGE", savedAppImage.value_or(""));
    setVariable("DQ8_SETTINGS_FILE", savedSettings.value_or(""));
    setVariable("RECOMPLAUNCHER_DATA", savedData.value_or(""));
    std::filesystem::remove_all(root, ec);
}

// The HD movies page, with no window: it opens only after the build, and its check mark counts the movies of the main
// shape in mods/movies, the player's own files included.
void hdMoviesPage() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hd-movies";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const Payload payload = testPayload(root, "v5");
    const std::optional<std::string> savedAppImage = environmentValue("APPIMAGE"),
                                     savedSettings = environmentValue("DQ8_SETTINGS_FILE"),
                                     savedData = environmentValue("RECOMPLAUNCHER_DATA");
    setVariable("APPIMAGE", "dq8-test.AppImage");
    setVariable("DQ8_SETTINGS_FILE", pathUtf8(root / "settings.ini"));
    setVariable("RECOMPLAUNCHER_DATA", pathUtf8(root / "data"));
    const std::filesystem::path a = root / "a", disc = root / "DQ8.iso";
    std::string error;
    require(unpackPayload(payload, unpackedSource(a), {}, error) == Unpacked::Copied, "the unpack copies: " + error);
    std::filesystem::create_directories(gamePath(unpackedSource(a)).parent_path(), ec);
    std::filesystem::create_directories(extractedDisc(a), ec);
    std::ofstream(gamePath(unpackedSource(a))) << "game";
    std::ofstream(extractedDisc(a) / "SLUS_212.07") << "elf";
    LauncherConfig overrides;
    overrides.workspace = pathUtf8(a);
    overrides.disc = pathUtf8(disc);
    {
        LauncherApp app({}, payload, nullptr, overrides);
        require(!app.pageReachable(Page::HdMovies), "the HD movies page waits for the build");
        markBuilt(unpackedSource(a), {a, payload.version, disc});
        app.update(1.0);
        require(app.pageReachable(Page::HdMovies), "the HD movies page opens once the game is built");

        // The 4:3 movies without the credits: the set the page's main shape needs, all of them the player's own files.
        const std::filesystem::path movies = extractedDisc(a) / "mods" / "movies";
        std::vector<std::string> rels;
        for (const dq8::hdmovies::Movie &movie : dq8::hdmovies::catalogue()) {
            if (movie.shape == dq8::hdmovies::Shape::Standard && movie.group != dq8::hdmovies::Group::Credits)
                rels.push_back(movie.rel);
        }
        require(rels.size() == 17, "the main shape has 17 movies without the credits");
        for (const std::string &rel : rels) {
            const std::filesystem::path file = movies / (rel + ".mp4");
            std::filesystem::create_directories(file.parent_path(), ec);
            std::ofstream(file, std::ios::binary) << "movie";
        }
        app.setPage(Page::HdMovies);
        app.update(2.0);
        require(app.pageDone(Page::HdMovies), "the movies in place count as made");
        std::filesystem::remove(movies / (rels.back() + ".mp4"), ec);
        app.setPage(Page::Play);
        app.update(3.0);
        app.setPage(Page::HdMovies);
        app.update(4.0);
        require(!app.pageDone(Page::HdMovies), "one movie missing leaves the page undone");

#if defined(_WIN32)
        // A generator holds the lock of its own folder for its whole run: the other job does not start meanwhile.
        const std::filesystem::path art = extractedDisc(a) / "mods" / "textures";
        const auto whileLocked = [&](const std::filesystem::path &folder, const auto &check) {
            std::filesystem::create_directories(folder / "_trabalho", ec);
            const HANDLE lock = CreateFileW((folder / "_trabalho" / "trava.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            OVERLAPPED start{};
            const bool held = lock != INVALID_HANDLE_VALUE &&
                              LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &start);
            const bool seen = held && check();
            if (lock != INVALID_HANDLE_VALUE)
                CloseHandle(lock);
            require(held, "the test holds the generator's lock");
            return seen;
        };
        require(app.hdArtClash().empty() && app.hdMoviesClash().empty() && app.buildClash().empty(),
                "nothing is in the way while no job works");
        require(whileLocked(art, [&] { return !app.hdMoviesClash().empty() && app.hdArtClash().empty(); }),
                "HD movies wait while HD art is made, and HD art is not stopped by itself");
        // The movies job also keeps the build back, which reads the job's status instead of its lock.
        std::filesystem::create_directories(movies / "_trabalho", ec);
        std::ofstream(movies / "_trabalho" / "status.txt", std::ios::binary | std::ios::trunc)
            << "version=1\nrecipe=1\nid=4\nstate=running\nbeat=1\nmovies=P01\n";
        require(whileLocked(movies, [&] {
                    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                    double now = 5.0;
                    while (app.buildClash().empty() && std::chrono::steady_clock::now() < until) {
                        app.update(now += 3.0);
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    return !app.hdArtClash().empty() && !app.buildClash().empty();
                }),
                "HD art and the build wait while HD movies are made");
#endif
    }
    setVariable("APPIMAGE", savedAppImage.value_or(""));
    setVariable("DQ8_SETTINGS_FILE", savedSettings.value_or(""));
    setVariable("RECOMPLAUNCHER_DATA", savedData.value_or(""));
    std::filesystem::remove_all(root, ec);
}

// The two HD jobs take turns: a start is refused, with the other job's sentence, while the other one is made.
void hdJobsTakeTurns() {
    require(hdJobClash(dq8::hdart::JobKind::Art, false).empty() && hdJobClash(dq8::hdart::JobKind::Movies, false).empty(),
            "nothing is refused while the other job is idle");
    require(hdJobClash(dq8::hdart::JobKind::Art, true) == "HD movies are being made. HD art can start when they end.",
            "HD art waits for the movies");
    require(hdJobClash(dq8::hdart::JobKind::Movies, true) == "HD art is being made. HD movies can start when it ends.",
            "the movies wait for HD art");
}

// The launcher reads a package's status with watchPackage, as it does at start. A finished pack that the generator
// made under an older recipe, or with no recipe named, is outdated; one made under the current recipe is not.
void hdArtOutdated() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-hdart-recipe";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const auto outdatedFor = [&](const std::string &name, const std::string &status) {
        const std::filesystem::path package = root / name;
        std::filesystem::create_directories(package / "_trabalho", ec);
        std::ofstream(package / "_trabalho" / "status.txt", std::ios::binary | std::ios::trunc) << status;
        dq8::hdart::HdArtJob job(dq8::hdart::pathToUtf8(root / "settings.ini"));
        job.watchPackage(dq8::hdart::pathToUtf8(package));
        const dq8::hdart::Snapshot shown = job.snapshot();
        require(shown.state == dq8::hdart::State::Done, name + ": the finished status is read");
        return shown.outdated;
    };
    require(outdatedFor("sem-receita", "version=1\nid=3\nstate=done\n"),
            "a pack whose status names no recipe is outdated");
    require(outdatedFor("receita-1", "version=1\nrecipe=1\nid=3\nstate=done\n"),
            "a pack made under recipe 1 is outdated");
    require(outdatedFor("receita-anterior", "version=1\nrecipe=2\nid=3\nstate=done\n"),
            "a pack made under the previous recipe is outdated");
    require(!outdatedFor("receita-atual", "version=1\nrecipe=3\nid=3\nstate=done\n"),
            "a pack made under the current recipe is not outdated");
    std::filesystem::remove_all(root, ec);
}

// The HD art page's Status: each job's result has its own line, and a folder copied by hand counts as installed.
void packStatusOf() {
    using dq8::hdart::Snapshot;
    using dq8::hdart::State;
    const auto job = [](State state, bool outdated = false, uint64_t failed = 0) {
        Snapshot snapshot;
        snapshot.state = state;
        snapshot.outdated = outdated;
        snapshot.failed = failed;
        return snapshot;
    };
    require(packStatus(0, job(State::None)) == PackStatus::NotInstalled, "an empty folder is not installed");
    require(packStatus(0, job(State::Done)) == PackStatus::NotInstalled, "a finished job with no images is not installed");
    require(packStatus(853, job(State::Done)) == PackStatus::InstalledCurrent, "a finished pack is current");
    require(packStatus(853, job(State::Done, true)) == PackStatus::Outdated, "a pack under an older recipe is outdated");
    require(packStatus(850, job(State::Done, false, 3)) == PackStatus::Missing, "failed images are missing");
    require(packStatus(17, job(State::Running)) == PackStatus::Making, "a job still making images is Making");
    require(packStatus(12, job(State::Error)) == PackStatus::Unfinished, "a failed job leaves an unfinished pack");
    // A job that stopped reporting: gone when no generator holds it, still making while one does.
    for (const State state : {State::Starting, State::Running, State::Cancelling}) {
        Snapshot stalled = job(state);
        stalled.interrupted = true;
        require(packStatus(17, stalled) == PackStatus::Unfinished, "a dead job leaves an unfinished pack");
        stalled.alive = true;
        require(packStatus(17, stalled) == PackStatus::Making, "a hung job is still Making");
    }

    // Copied by hand: the image is there, and no job has written a status for it.
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-pack-status";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "icones", ec);
    std::ofstream(root / "icones" / "0123456789abcdef.png", std::ios::binary) << "png";
    const uint64_t images = dq8::hdart::countPackImages(dq8::hdart::pathToUtf8(root));
    require(images == 1, "the image copied by hand is counted");
    require(packStatus(images, Snapshot{}) == PackStatus::InstalledUnknown, "a pack copied by hand is installed");
    std::filesystem::remove_all(root, ec);
}

// The pack script's lines, read the way the client reads them: progress and the counts with result=ok, or one
// error= line. A line outside the contract changes nothing.
void packLines() {
    PackReport report;
    readPackLine("progress=3/10", report);
    require(report.done == 3 && report.total == 10 && !report.finished, "progress=3/10 is 3 of 10");
    for (const char *line : {"images=853", "recipe=2", "recipe_state=older", "new=4", "same=800", "different=2",
                             "skipped=1", "missing=46", "result=ok"})
        readPackLine(line, report);
    require(report.finished && report.images == 853 && report.recipe == 2 && report.recipeState == "older" &&
                report.added == 4 && report.same == 800 && report.different == 2 && report.skipped == 1 &&
                report.missing == 46,
            "the counts and result=ok are read");

    PackReport ignored;
    for (const char *line : {"Traceback (most recent call last):", "progress=x/10", "progress=5", "images=-1",
                             "images=12345678901234", "recipe_state=ancient", "result=maybe", "unknown=7", "", "="})
        readPackLine(line, ignored);
    require(ignored.done == 0 && ignored.total == 0 && !ignored.finished && ignored.images == 0 &&
                ignored.recipeState.empty() && ignored.error.empty(),
            "lines outside the contract change nothing");
    readPackLine("error=The zip has no manifest (a=b).", ignored);
    require(ignored.error == "The zip has no manifest (a=b).", "an error keeps its whole sentence, '=' included");

    PackReport published;
    readPackLine("stage=publish", published);
    require(published.publishing && !published.finished && published.stray.empty(),
            "stage=publish marks the publish stage, and is a line of the contract");
    PackReport traced;
    readPackLine("Traceback (most recent call last):", traced);
    readPackLine("NotImplementedError: a zip feature this Python does not read", traced);
    require(traced.stray == "NotImplementedError: a zip feature this Python does not read" && traced.error.empty() &&
                traced.done == 0 && !traced.publishing,
            "the last line outside the contract is kept as the stray line, and changes no count");
}

// Each exit code is one outcome. 0 and 1 also need the script's own last line, so a Python that dies with 1 is a
// failure, not a refused zip.
void packExitCodes() {
    PackReport done, refused;
    readPackLine("result=ok", done);
    readPackLine("error=The zip is refused.", refused);
    require(packOutcome(0, done) == PackOutcome::Done, "0 with result=ok is done");
    require(packOutcome(0, PackReport{}) == PackOutcome::Failed, "0 without result=ok is a failure");
    require(packOutcome(1, refused) == PackOutcome::Refused, "1 with an error line is a refused zip");
    require(packOutcome(1, PackReport{}) == PackOutcome::Failed, "1 without one is a failure, not a refusal");
    require(packOutcome(2, refused) == PackOutcome::Failed, "2 is a disk or permission failure");
    require(packOutcome(3, PackReport{}) == PackOutcome::Busy, "3 is a folder in use");
    require(packOutcome(4, PackReport{}) == PackOutcome::Cancelled, "4 is a cancelled run");
    require(packOutcome(-1, PackReport{}) == PackOutcome::Failed && packOutcome(9, PackReport{}) == PackOutcome::Failed,
            "any other code is a failure");
}

// The command line: the Python in isolated mode, then the script, the action and the folders, all as UTF-8. An
// import names its mode, and no other action does.
void packCommands() {
    const PackTools tools{std::filesystem::path("python"), std::filesystem::path("tools") / "hdtex" / "pacote_zip.py"};
    const std::filesystem::path folder = unicodeFolder() / "pacote", zip = unicodeFolder() / "pacote.zip";
    const std::string script = pathUtf8(tools.script);
    const std::vector<std::string> replaced =
        packCommand(tools, PackRequest{PackAction::Import, folder, zip, PackImportMode::ReplaceAll});
    require(replaced == std::vector<std::string>{"python", "-I", "-X", "utf8", script, "importar", "--pacote",
                                                 pathUtf8(folder), "--zip", pathUtf8(zip), "--modo", "substituir"},
            "an import that replaces, with the accented folders as UTF-8: " + pathUtf8(folder));
    require(packCommand(tools, PackRequest{PackAction::Import, folder, zip}).back() == "completar",
            "an import adds the missing images by default");
    const std::vector<std::string> exported = packCommand(tools, PackRequest{PackAction::Export, folder, zip});
    require(exported.size() == 10u && exported[5] == "exportar" && exported.back() == pathUtf8(zip),
            "an export has no mode");
    require(packCommand(tools, PackRequest{PackAction::Examine, folder, zip})[5] == "examinar",
            "an examine names its action");
}

// The payload's Python and script, or nothing: a payload with no Python, or a folder with no script, finds nothing and
// says what is missing.
void packTools() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-pack-tools";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    Payload payload;
    payload.python = root / "payload" / "tools" / "python" / "python.exe";
    payload.source = root / "payload" / "source";
    const std::filesystem::path script = payload.source / "tools" / "hdtex" / "pacote_zip.py";
    std::filesystem::create_directories(script.parent_path(), ec);
    std::filesystem::create_directories(payload.python.parent_path(), ec);
    std::ofstream(script) << "# the script";
    PackTools tools;
    std::string error;
    require(!findPackTools(&payload, root, tools, error) && error.find("Python") != std::string::npos,
            "a payload with no Python finds nothing, and says so: " + error);
    std::ofstream(payload.python) << "python";
    require(findPackTools(&payload, root, tools, error) && tools.python == payload.python && tools.script == script,
            "a payload's Python and script are the ones it carries: " + error);
    std::filesystem::remove(script, ec);
    require(!findPackTools(&payload, root, tools, error) && error.find("pacote_zip.py") != std::string::npos,
            "a payload with no script names the script");
    require(!findPackTools(nullptr, root / "checkout", tools, error) && !error.empty(),
            "a checkout with no script finds nothing, with or without a system Python");
    std::filesystem::remove_all(root, ec);
}

// The stand-in for the script, for packJobs: this program run as --pack-probe MODE CODE OUT ARGS... writes ARGS, one per
// line, to OUT and prints them. Mode run exits with CODE. Mode wait exits with CODE once the cancel request in ARGS[0]
// (the package folder) appears, or with 0 after thirty seconds. Mode ignore sleeps for a minute. Mode publish sleeps
// for seven seconds, past the grace, then writes OUT.end and exits with CODE.
int packProbe(int argc, char **argv) {
    if (argc < 6)
        return 2;
    const std::string mode = argv[2];
    const int code = std::atoi(argv[3]);
    {
        std::ofstream out(utf8Path(argv[4]), std::ios::binary | std::ios::trunc);
        for (int i = 5; i < argc; ++i) {
            out << argv[i] << '\n';
            std::printf("%s\n", argv[i]);
        }
    }
    std::fflush(stdout);
    if (mode == "ignore") {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    if (mode == "publish") {
        std::this_thread::sleep_for(std::chrono::seconds(7));
        std::filesystem::path finished = utf8Path(argv[4]);
        finished += ".end";
        std::ofstream(finished) << "end\n";
        return code;
    }
    if (mode == "wait") {
        const std::filesystem::path request = utf8Path(argv[5]) / "_trabalho" / "cancelar-pacote";
        for (int tick = 0; tick < 3000 && !std::filesystem::exists(request); ++tick)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return std::filesystem::exists(request) ? code : 0;
    }
    return code;
}

// Waits until the job's run has ended, a minute at most, and returns what it ended with.
PackJob::Snapshot settled(const PackJob &job) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    PackJob::Snapshot shown = job.snapshot();
    while (shown.running && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        shown = job.snapshot();
    }
    return shown;
}

// Waits until the job's run reports the publish stage, a minute at most, and says whether it did.
bool waitForPublish(const PackJob &job) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!job.snapshot().report.publishing && std::chrono::steady_clock::now() < limit)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return job.snapshot().report.publishing;
}

// The pack job, through packProbe in place of the script. Its lines and exit code come back as the outcome; the
// arguments reach it unchanged, the accented folder too; a program that cannot start is a failed run; a second start
// is refused; a request to stop is heeded, and a run that ignores it is killed; closing a job ends its run.
void packJobs(const std::string &self) {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-pack-job";
    const std::filesystem::path folder = unicodeFolder() / "pacote", out = root / "args.txt";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::remove_all(unicodeFolder(), ec);
    std::filesystem::create_directories(root, ec);
    const auto probeArgs = [&](const std::string &mode, const std::string &code, const std::vector<std::string> &lines) {
        std::vector<std::string> args = {self, "--pack-probe", mode, code, pathUtf8(out), pathUtf8(folder)};
        args.insert(args.end(), lines.begin(), lines.end());
        return args;
    };
    std::string error;

    {
        PackJob job;
        const std::vector<std::string> args = probeArgs(
            "run", "0", {"progress=1/2", "progress=2/2", "images=2", "recipe=2", "recipe_state=current", "result=ok"});
        require(job.start(args, ChildEnvironment{}, folder, error), "a run starts: " + error);
        const PackJob::Snapshot shown = settled(job);
        require(shown.ended && shown.outcome == PackOutcome::Done && shown.exitCode == 0 && shown.report.finished &&
                    shown.report.done == 2 && shown.report.images == 2 && shown.report.recipeState == "current",
                "its lines come back as the report: " + shown.error);
        std::ifstream file(out, std::ios::binary);
        std::vector<std::string> received;
        for (std::string line; std::getline(file, line);)
            received.push_back(line);
        require(received.size() + 5u == args.size() && std::equal(received.begin(), received.end(), args.begin() + 5),
                "every argument reaches the script unchanged, the accented folder too");
    }

    const auto settledRun = [&](const std::string &code, const std::vector<std::string> &lines) {
        PackJob job;
        std::string startError;
        require(job.start(probeArgs("run", code, lines), ChildEnvironment{}, folder, startError),
                "a run starts: " + startError);
        return settled(job);
    };
    const PackJob::Snapshot refused = settledRun("1", {"error=The zip has no manifest."});
    require(refused.outcome == PackOutcome::Refused && refused.exitCode == 1 &&
                refused.report.error == "The zip has no manifest.",
            "exit 1 with an error line is a refused zip");
    require(settledRun("2", {"error=The disk is full."}).outcome == PackOutcome::Failed, "exit 2 is a failure");
    require(settledRun("3", {"error=Another run holds the folder."}).outcome == PackOutcome::Busy,
            "exit 3 is a folder in use");
    require(settledRun("4", {"error=Cancelled."}).outcome == PackOutcome::Cancelled, "exit 4 is a cancelled run");
    const std::string tracebackEnd = "NotImplementedError: a zip feature this Python does not read";
    const PackJob::Snapshot traced = settledRun("1", {"Traceback (most recent call last):", tracebackEnd});
    require(traced.outcome == PackOutcome::Failed && traced.report.error == tracebackEnd,
            "a run that fails with no error= line gives its last line outside the contract as the reason: " +
                traced.report.error);

    {
        PackJob job;
        require(job.start({"dq8-no-such-python", "-I"}, ChildEnvironment{}, folder, error),
                "a program that cannot start is accepted, and its run fails: " + error);
        const PackJob::Snapshot shown = settled(job);
        require(shown.ended && shown.outcome == PackOutcome::Failed && shown.exitCode == -1 &&
                    shown.error.find("Could not start") != std::string::npos,
                "and the run says it could not start: " + shown.error);
    }

    {
        PackJob job;
        require(job.start(probeArgs("wait", "4", {}), ChildEnvironment{}, folder, error),
                "a run that waits for the request starts: " + error);
        const auto began = std::chrono::steady_clock::now();
        job.cancel();
        const PackJob::Snapshot shown = settled(job);
        require(shown.outcome == PackOutcome::Cancelled &&
                    std::chrono::steady_clock::now() - began < std::chrono::seconds(10),
                "a script that answers the request ends at once, as cancelled");
        require(!std::filesystem::exists(folder / "_trabalho" / "cancelar-pacote", ec),
                "and the request is removed when the run ends");
    }

    {
        // A request left by an earlier run is removed when a new run starts, so it cannot stop this one.
        std::filesystem::create_directories(folder / "_trabalho", ec);
        std::ofstream(folder / "_trabalho" / "cancelar-pacote", std::ios::binary) << "old\n";
        PackJob job;
        require(job.start(probeArgs("ignore", "0", {}), ChildEnvironment{}, folder, error),
                "a run starts over an old request: " + error);
        require(!std::filesystem::exists(folder / "_trabalho" / "cancelar-pacote", ec),
                "starting a run removes the request an earlier run left");
    }

    {
        // From the publish stage on, no request to stop is written and the run is not killed: it ends as done.
        PackJob job;
        require(job.start(probeArgs("publish", "0", {"stage=publish", "result=ok"}), ChildEnvironment{}, folder, error),
                "a run that publishes starts: " + error);
        require(waitForPublish(job), "the publish stage is read");
        job.cancel();
        require(!std::filesystem::exists(folder / "_trabalho" / "cancelar-pacote", ec),
                "a request to stop during publication is not written");
        const PackJob::Snapshot shown = settled(job);
        require(shown.outcome == PackOutcome::Done && shown.exitCode == 0,
                "and the run is not killed, so it ends as done: " + shown.error);
    }

    {
        // Closing the job during publication waits for the run to end, and the run is not killed.
        std::filesystem::path finished = out;
        finished += ".end";
        std::filesystem::remove(finished, ec);
        {
            PackJob job;
            require(job.start(probeArgs("publish", "0", {"stage=publish", "result=ok"}), ChildEnvironment{}, folder,
                                error),
                    "a run that publishes starts for the close: " + error);
            require(waitForPublish(job), "the publish stage is read before the close");
        }
        require(std::filesystem::exists(finished, ec),
                "closing the job waits for a publishing run, which is not killed");
    }

    {
        PackJob job;
        const std::vector<std::string> ignoring = probeArgs("ignore", "0", {});
        require(job.start(ignoring, ChildEnvironment{}, folder, error), "a run that ignores requests starts: " + error);
        require(!job.start(ignoring, ChildEnvironment{}, folder, error) && error.find("still running") != std::string::npos,
                "a second start while a run goes is refused");
        const auto began = std::chrono::steady_clock::now();
        job.cancel();
        const PackJob::Snapshot shown = settled(job);
        const auto took = std::chrono::steady_clock::now() - began;
        require(shown.outcome == PackOutcome::Cancelled && took >= std::chrono::seconds(4) &&
                    took < std::chrono::seconds(30),
                "a request that is ignored ends in a kill after the grace: " + shown.error);
    }

    {
        const auto began = std::chrono::steady_clock::now();
        {
            PackJob job;
            require(job.start(probeArgs("ignore", "0", {}), ChildEnvironment{}, folder, error),
                    "a run starts for the close: " + error);
        }
        require(std::chrono::steady_clock::now() - began < std::chrono::seconds(30),
                "closing a job with a run going returns once the run is killed");
    }
    std::filesystem::remove_all(root, ec);
    std::filesystem::remove_all(unicodeFolder(), ec);
}

// The real script, when this checkout has it and a Python can run it: a file that is not a zip is refused with exit 1
// and one error line, and the package folder is left empty.
void packScript(const std::filesystem::path &repo) {
    PackTools tools;
    std::string error;
    if (!findPackTools(nullptr, repo, tools, error)) {
        std::printf("note: the pack script was not run: %s\n", error.c_str());
        return;
    }
    const std::filesystem::path root = unicodeFolder(), folder = root / "pacote", zip = root / "nao-e-zip.zip";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(folder, ec);
    std::ofstream(zip, std::ios::binary) << "not a zip";
    PackJob job;
    require(job.start(packCommand(tools, PackRequest{PackAction::Examine, folder, zip}), ChildEnvironment{}, folder,
                      error),
            "the script starts: " + error);
    const PackJob::Snapshot shown = settled(job);
    require(shown.outcome == PackOutcome::Refused && shown.exitCode == 1 && !shown.report.error.empty(),
            "a file that is not a zip is refused with one error line: " + shown.error);
    require(std::filesystem::is_empty(folder, ec), "and the package folder stays empty");
    std::filesystem::remove_all(root, ec);
}

// The search behind the locator's Python: the first folder that holds the file, and no Store alias.
void programSearch() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-search";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path search = root / "search";
    std::filesystem::create_directories(search / "first", ec);
    std::filesystem::create_directories(search / "second" / "WindowsApps", ec);
    std::ofstream(search / "first" / "tool.exe") << "tool";
    std::ofstream(search / "second" / "tool.exe") << "tool";
    std::ofstream(search / "second" / "WindowsApps" / "store.exe") << "alias";
#if defined(_WIN32)
    const char separator = ';';
#else
    const char separator = ':';
#endif
    const std::string list = pathUtf8(search / "missing") + separator + pathUtf8(search / "first") + separator +
                             pathUtf8(search / "second");
    require(findProgram("tool.exe", list) == search / "first" / "tool.exe",
            "the first folder on the search path that holds the file");
    require(findProgram("absent.exe", list).empty() && findProgram("tool.exe", "").empty(),
            "nothing is found in a search that lacks the file, or an empty one");
#if defined(_WIN32)
    require(findProgram("store.exe", pathUtf8(search / "second" / "WindowsApps")).empty(),
            "a Store alias in WindowsApps is skipped");
#endif
    std::filesystem::remove_all(root, ec);
}
// A folder holding a Cygwin or MSYS runtime is one whatever its name. Cygwin's
// folders stay off PATH; MSYS's stay, since Git for Windows runs its scripts with
// the sh in usr\bin. Neither ever supplies a program a build uses.
void runtimeFolders() {
#if defined(_WIN32)
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-runtimes";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path cygwin = root / "tools", msys = root / "msys", plain = root / "cygwin64",
                                python = root / "python";
    for (const std::filesystem::path &dir : {cygwin, msys, plain, python})
        std::filesystem::create_directories(dir, ec);
    std::ofstream(cygwin / "cygwin1.dll") << "dll";
    std::ofstream(msys / "msys-2.0.dll") << "dll";
    std::ofstream(cygwin / "python.exe") << "exe";
    std::ofstream(msys / "python.exe") << "exe";
    std::ofstream(python / "python.exe") << "exe";
    require(cygwinRuntimeDir(pathUtf8(cygwin)) && !cygwinRuntimeDir(pathUtf8(msys)),
            "a folder with cygwin1.dll is Cygwin's, whatever its name; msys-2.0.dll alone is not");
    require(posixRuntimeDir(pathUtf8(cygwin)) && posixRuntimeDir(pathUtf8(msys)),
            "a folder with cygwin1.dll or msys-2.0.dll is a runtime folder");
    require(!posixRuntimeDir(pathUtf8(plain)) && !posixRuntimeDir(pathUtf8(python)) && !posixRuntimeDir(""),
            "a folder named cygwin64 without its runtime is not one, nor is an empty entry");
    const std::string path = joinedPath({pathUtf8(cygwin), pathUtf8(plain), pathUtf8(msys)});
    require(path.starts_with(pathUtf8(plain) + ";") && path.find(pathUtf8(cygwin)) == std::string::npos &&
                path.find(pathUtf8(msys)) != std::string::npos,
            "PATH keeps the folders without Cygwin's runtime, in order, and leaves Cygwin's out");
    // A checkout translates with the python it finds: never a Cygwin or MSYS one.
    require(findProgram("python.exe", joinedPath({pathUtf8(cygwin)})).parent_path() != cygwin,
            "a Cygwin python is not the one found");
    require(findProgram("python.exe", joinedPath({pathUtf8(msys)})).parent_path() != msys,
            "an MSYS python is not the one found");
    require(findProgram("python.exe", joinedPath({pathUtf8(cygwin), pathUtf8(python)})).parent_path() == python,
            "the next python on PATH is");
    std::filesystem::remove_all(root, ec);
#endif
}

// Of the copies of a program, the first one that is no Cygwin or MSYS copy and works.
void nativePrograms() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-native";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path cygwin = root / "cygwin", broken = root / "broken", native = root / "native",
                                missing = root / "missing";
    for (const std::filesystem::path &dir : {cygwin, broken, native}) {
        std::filesystem::create_directories(dir, ec);
        std::ofstream(dir / "tool.exe") << "exe";
    }
    std::ofstream(cygwin / "cygwin1.dll") << "dll";
    // The Cygwin copy would work too; only its folder keeps it out.
    const auto works = [&](const std::filesystem::path &program) -> std::string {
        if (program.parent_path() == broken)
            return {};
        return program.parent_path() == native ? "1.2.3" : "9.9.9";
    };
    const FoundProgram found = firstWorkingProgram({{"Missing", missing / "tool.exe"},
                                                    {"Cygwin", cygwin / "tool.exe"},
                                                    {"Broken", broken / "tool.exe"},
                                                    {"Native", native / "tool.exe"}},
                                                   works);
    require(firstWorkingProgram({{"Missing", missing / "tool.exe"}, {"Native", native / "tool.exe"}}, works)
                    .origin == "Native",
            "a copy that is there and works is taken");
#if defined(_WIN32)
    require(found.origin == "Native" && found.version == "1.2.3" && found.path == native / "tool.exe",
            "a Cygwin copy is passed over, a broken one too: " + found.origin);
#else
    require(found.origin == "Cygwin", "off Windows the first working copy is taken");
#endif
    require(firstWorkingProgram({{"Missing", missing / "tool.exe"}, {"Broken", broken / "tool.exe"}}, works).path.empty(),
            "nothing is found when no copy exists or works");
    std::filesystem::remove_all(root, ec);
}

// The cache names the CMake and Ninja it was configured with; another pair, such
// as Cygwin's, starts the build over.
void cacheTools() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-cache-tools";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path build = root / "build";
    std::filesystem::create_directories(build, ec);
    const std::string cmake = "C:/Program Files (x86)/VS/CMake/bin/cmake.exe", ninja = "C:\\VS\\Ninja\\ninja.exe";
    require(cacheUsesTools(root / "never-configured", cmake, ninja), "no cache, nothing to name");
    const auto cache = [&](const std::string &lines) {
        std::ofstream(build / "CMakeCache.txt", std::ios::binary | std::ios::trunc) << lines;
    };
    cache("CMAKE_COMMAND:INTERNAL=C:/Program Files (x86)/VS/CMake/bin/cmake.exe\n"
          "CMAKE_MAKE_PROGRAM:FILEPATH=C:/VS/Ninja/ninja.exe\n");
    require(cacheUsesTools(build, cmake, ninja), "a cache with the same CMake and Ninja");
    cache("CMAKE_COMMAND:INTERNAL=C:\\Program Files (x86)\\VS\\CMake\\bin\\cmake.exe\r\n"
          "CMAKE_MAKE_PROGRAM:FILEPATH=C:\\VS\\Ninja\\ninja.exe\r\n");
    require(cacheUsesTools(build, cmake, ninja), "the same files written with backslashes and CRLF");
    cache("CMAKE_COMMAND:INTERNAL=/usr/bin/cmake\nCMAKE_MAKE_PROGRAM:FILEPATH=/usr/bin/ninja\n");
    require(!cacheUsesTools(build, cmake, ninja), "a cache made with Cygwin's CMake and Ninja starts over");
    cache("CMAKE_COMMAND:INTERNAL=C:/Program Files (x86)/VS/CMake/bin/cmake.exe\n"
          "CMAKE_MAKE_PROGRAM:FILEPATH=/usr/bin/ninja\n");
    require(!cacheUsesTools(build, cmake, ninja), "and so does one whose Ninja is another");
    cache("CMAKE_GENERATOR:INTERNAL=Ninja\n");
    require(!cacheUsesTools(build, cmake, ninja), "a cache without the two lines starts over");
    std::filesystem::remove_all(root, ec);
}

// A configure starts over, with the Visual Studio compiler named again, when its
// build folder moved, its cache names other tools or another compiler, or there
// is no cache. A kept cache is configured as it is. Each flag comes only once.
void freshConfigure() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-fresh";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path build = root / "build", elsewhere = root / "moved" / "build";
    const std::filesystem::path cl = root / "MSVC" / "14.44" / "cl.exe", clang = root / "LLVM" / "clang++.exe",
                                cmake = root / "tools" / "cmake.exe", otherCmake = root / "other" / "cmake.exe",
                                ninja = root / "tools" / "ninja.exe", otherNinja = root / "other" / "ninja.exe";
    for (const std::filesystem::path &file : {cl, clang, cmake, otherCmake, ninja, otherNinja}) {
        std::filesystem::create_directories(file.parent_path(), ec);
        std::ofstream(file) << "exe";
    }
    std::filesystem::create_directories(build, ec);
    const std::string cmakeText = pathUtf8(cmake), ninjaText = pathUtf8(ninja);
    // The cache a configure leaves: the folder it was made in, and the tools and compiler it names.
    const auto writeCache = [&](const std::filesystem::path &madeIn, const std::filesystem::path &cmakeUsed,
                                const std::filesystem::path &ninjaUsed, const std::filesystem::path &compiler) {
        std::ofstream(build / "CMakeCache.txt", std::ios::binary | std::ios::trunc)
            << "CMAKE_CACHEFILE_DIR:INTERNAL=" << madeIn.generic_string() << "\n"
            << "CMAKE_COMMAND:INTERNAL=" << cmakeUsed.generic_string() << "\n"
            << "CMAKE_MAKE_PROGRAM:FILEPATH=" << ninjaUsed.generic_string() << "\n"
            << "CMAKE_C_COMPILER:FILEPATH=" << compiler.generic_string() << "\n"
            << "CMAKE_CXX_COMPILER:FILEPATH=" << compiler.generic_string() << "\n";
    };
    // What the launcher passes CMake for this build folder, without a payload.
    const auto configure = [&] {
        return configureArguments(build, {"-S", "source", "-B", pathUtf8(build), "-G", "Ninja"}, {}, cmakeText,
                                  ninjaText);
    };
    // How many times an argument is in the list: a flag given twice means a configure gone wrong.
    const auto times = [](const std::vector<std::string> &args, const std::string &arg) {
        return std::count(args.begin(), args.end(), arg);
    };
    // Starts over: --fresh once and, on Windows, the Visual Studio compiler named once for each language.
    const auto startsOver = [&](const std::vector<std::string> &args) {
        bool ok = times(args, "--fresh") == 1;
#if defined(_WIN32)
        ok = ok && times(args, "-DCMAKE_C_COMPILER=cl") == 1 && times(args, "-DCMAKE_CXX_COMPILER=cl") == 1;
#endif
        return ok;
    };
    // Keeps the cache: no --fresh, and no compiler named.
    const auto keepsCache = [&](const std::vector<std::string> &args) {
        return times(args, "--fresh") == 0 && times(args, "-DCMAKE_C_COMPILER=cl") == 0 &&
               times(args, "-DCMAKE_CXX_COMPILER=cl") == 0;
    };

    // A kept cache, made in this folder with these tools and Visual Studio's compiler.
    writeCache(build, cmake, ninja, cl);
    require(keepsCache(configure()), "a kept cache has no --fresh, and the compiler is not named again");
    // The build folder moved since it was configured.
    writeCache(elsewhere, cmake, ninja, cl);
    require(startsOver(configure()), "a moved build folder starts over, with the compiler named again");
#if defined(_WIN32)
    // The cache names another CMake, then another Ninja, then another compiler, then all of them at once.
    writeCache(build, otherCmake, ninja, cl);
    require(startsOver(configure()), "a cache made with another CMake starts over");
    writeCache(build, cmake, otherNinja, cl);
    require(startsOver(configure()), "a cache made with another Ninja starts over");
    writeCache(build, cmake, ninja, clang);
    require(startsOver(configure()), "a cache made with another compiler starts over");
    writeCache(elsewhere, otherCmake, otherNinja, clang);
    require(startsOver(configure()), "all of those at once start over, each flag once");
#endif
    // Without a cache, Windows starts over with the compiler named; elsewhere there is nothing to start over.
    std::filesystem::remove(build / "CMakeCache.txt", ec);
#if defined(_WIN32)
    require(startsOver(configure()), "with no cache, the build starts over with the compiler named");
#else
    require(keepsCache(configure()), "with no cache, a build starts over only when its folder moved");
#endif
    std::filesystem::remove_all(root, ec);
}

// The game's configure command carries exactly one runtime AVX2 switch: ON on a
// processor that runs AVX2, OFF on one that does not.
void gameConfigureAvx2() {
    const auto avx2Switches = [](const std::vector<std::string> &command) {
        std::vector<std::string> found;
        for (const std::string &arg : command)
            if (arg.rfind("-DPS2X_ENABLE_AVX2=", 0) == 0)
                found.push_back(arg);
        return found;
    };
    const std::vector<std::string> with = avx2Switches(gameConfigureCommand("cmake", "repo", "build", true));
    require(with == std::vector<std::string>{"-DPS2X_ENABLE_AVX2=ON"},
            "a processor with AVX2 gets exactly one AVX2 switch, ON");
    const std::vector<std::string> without = avx2Switches(gameConfigureCommand("cmake", "repo", "build", false));
    require(without == std::vector<std::string>{"-DPS2X_ENABLE_AVX2=OFF"},
            "a processor without AVX2 gets exactly one AVX2 switch, OFF");
}

#if defined(_WIN32)
// The CMake and Ninja a Windows build runs come from Visual Studio, and Tools
// reports the same copies.
void buildTools() {
    const ChildEnvironment environment{extraToolDirs(), {}};
    const WindowsBuildTools tools = windowsBuildTools(environment, nullptr);
    require(tools.ready(), "CMake and Ninja are found on the Windows runner");
    const std::string cmake = pathUtf8(tools.cmake.path), ninja = pathUtf8(tools.ninja.path);
    const auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    };
    require(lower(cmake).find("cygwin") == std::string::npos && lower(cmake).find("msys") == std::string::npos &&
                lower(ninja).find("cygwin") == std::string::npos && lower(ninja).find("msys") == std::string::npos,
            "neither is a Cygwin or MSYS copy: " + cmake + ", " + ninja);
    require(versionAtLeast(parseVersion(tools.cmake.version), {3, 24}), "CMake is 3.24 or newer: " + tools.cmake.version);
    require(!tools.ninja.version.empty(), "Ninja reports its version");
    if (!visualStudioInstallPath(environment).empty())
        require(tools.cmake.origin == "Visual Studio" && tools.ninja.origin == "Visual Studio",
                "Visual Studio's own copies come first: " + tools.cmake.origin + ", " + tools.ninja.origin);
    const ToolReport report = checkTools(environment, nullptr);
    const auto row = [&](const char *name) -> const ToolCheck * {
        for (const ToolCheck &tool : report.tools)
            if (tool.name == name)
                return &tool;
        return nullptr;
    };
    require(row("CMake") && row("CMake")->usable() && row("CMake")->path == cmake,
            "Tools reports the CMake the build runs");
    require(row("Ninja") && row("Ninja")->usable() && row("Ninja")->path == ninja,
            "and the Ninja the build runs");
}

// A build's children do not inherit what would steer it to another compiler,
// generator or Python: a developer prompt left open, an old Unix CMake, a compiler
// wrapper. The launcher's own variables come through, and so does VSLANG, which the
// build asks for. A control variable proves that the child sees what is set here.
void steeringVariables() {
    const std::vector<std::pair<const char *, const char *>> steering = {
        {"CC", "gcc"},                                  {"CXX", "g++"},
        {"CFLAGS", "-O0"},                              {"CL", "/invalido"},
        {"_CL_", "/invalido"},                          {"LINK", "/invalido"},
        {"CMAKE_GENERATOR", "Unix Makefiles"},          {"CMAKE_GENERATOR_PLATFORM", "x64"},
        {"CMAKE_TOOLCHAIN_FILE", "C:\\dq8-no-toolchain.cmake"}, {"CMAKE_C_COMPILER_LAUNCHER", "ccache"},
        {"CMAKE_PREFIX_PATH", "C:\\dq8-no-prefix"},     {"MAKEFLAGS", "-k"},
        {"PYTHONHOME", "C:\\dq8-no-python"},            {"PYTHONPATH", "C:\\dq8-no-python"},
        {"INCLUDE", "C:\\dq8-no-include"},              {"LIB", "C:\\dq8-no-lib"},
        {"DevEnvDir", "C:\\dq8-no-devenv\\"},           {"VSINSTALLDIR", "C:\\dq8-no-vs\\"},
        {"VS160COMNTOOLS", "C:\\dq8-no-vs\\"}};
    const std::vector<std::pair<const char *, const char *>> kept = {{"VSLANG", "1033"},
                                                                     {"DQ8_LAUNCHER_CONTROL", "yes"}};
    std::vector<std::pair<std::string, std::optional<std::string>>> before;
    for (const auto &[name, value] : steering) {
        const char *old = SDL_getenv_unsafe(name);
        before.emplace_back(name, old ? std::optional<std::string>(old) : std::nullopt);
        SDL_setenv_unsafe(name, value, 1);
    }
    for (const auto &[name, value] : kept) {
        const char *old = SDL_getenv_unsafe(name);
        before.emplace_back(name, old ? std::optional<std::string>(old) : std::nullopt);
        SDL_setenv_unsafe(name, value, 1);
    }
    const ChildEnvironment environment{{}, {{"NINJA_STATUS", "[%f/%t] "}}};
    std::vector<std::pair<std::string, std::string>> seen;
    std::string error;
    const std::atomic<bool> never{false};
    const int code = runProcess({"cmd", "/d", "/c", "set"}, environment,
                                [&](const std::string &line) {
                                    const size_t equals = line.find('=');
                                    if (equals != std::string::npos && equals > 0u)
                                        seen.emplace_back(line.substr(0, equals), line.substr(equals + 1u));
                                },
                                never, error);
    for (const auto &[name, old] : before) {
        if (old)
            SDL_setenv_unsafe(name.c_str(), old->c_str(), 1);
        else
            SDL_unsetenv_unsafe(name.c_str());
    }
    require(code == 0, "cmd.exe prints the child's environment: " + error);
    const auto valueOf = [&](const char *wanted) -> std::optional<std::string> {
        for (const auto &[name, value] : seen)
            if (SDL_strcasecmp(name.c_str(), wanted) == 0)
                return value;
        return std::nullopt;
    };
    require(valueOf("DQ8_LAUNCHER_CONTROL") == "yes", "the control variable reaches the child, so the check means something");
    for (const auto &[name, value] : steering)
        require(!valueOf(name), std::string("removed from the child: ") + name);
    require(valueOf("VSLANG") == "1033", "VSLANG stays, as the build asks for English compiler messages");
    require(valueOf("NINJA_STATUS") == "[%f/%t] ", "the launcher's own NINJA_STATUS comes through");
    require(valueOf("PATH").has_value(), "PATH stays");
}

// The batch that runs CMake after vcvars64.bat sees no Cygwin or MSYS folder on
// PATH, even one the launcher was given first.
void batchPath() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "dq8-launcher-batch-path";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path cygwin = root / "cygwin", workspace = root / "logs";
    std::filesystem::create_directories(cygwin, ec);
    std::filesystem::create_directories(workspace, ec);
    std::ofstream(cygwin / "cygwin1.dll") << "dll";
    // cmake -E environment prints the batch's environment; the batch passes its arguments quoted, so cmd.exe
    // itself cannot be asked for it.
    const WindowsBuildTools built = windowsBuildTools(ChildEnvironment{extraToolDirs(), {}}, nullptr);
    require(built.ready(), "CMake is found for the batch");
    ChildEnvironment environment{{pathUtf8(cygwin)}, {}};
    const std::vector<std::string> command =
        withCompilerEnvironment({pathUtf8(built.cmake.path), "-E", "environment"}, workspace, environment);
    std::vector<std::string> lines;
    std::string error;
    const std::atomic<bool> never{false};
    const int code = runProcess(command, environment, [&](const std::string &line) { lines.push_back(line); }, never,
                                error);
    require(code == 0, "the batch runs: " + error);
    std::string path;
    bool afterVcvars = false;
    for (const std::string &line : lines) {
        if (SDL_strncasecmp(line.c_str(), "PATH=", 5) == 0)
            path = line.substr(5u);
        afterVcvars = afterVcvars || line.starts_with("VSCMD_VER=") || line.starts_with("VCToolsInstallDir=");
    }
    require(!path.empty() && path.find(pathUtf8(cygwin)) == std::string::npos,
            "PATH after vcvars64.bat has no Cygwin or MSYS folder");
    if (!visualStudioInstallPath(environment).empty())
        require(afterVcvars, "vcvars64.bat ran in the batch");
    require(removeFolderSoon(root), "the batch's folder is removed once the batch lets go of its log");
}

// --configure-probe REPO BUILD: the launcher's two CMake configures of a checkout,
// the recompiler's and the game's, as Pipeline::run makes them, with CMake and
// Ninja chosen by windowsBuildTools and every child's environment cleaned by
// spawn. Everything is written under BUILD, never under REPO's own build folder.
// The children start in a hostile environment: Cygwin's folder first, CC=gcc,
// CMAKE_GENERATOR="Unix Makefiles", CL=/invalido.
int configureProbe(const std::string &repoText, const std::string &buildText) {
    const std::filesystem::path repo = utf8Path(repoText), build = utf8Path(buildText), logs = build / "logs";
    std::error_code ec;
    std::filesystem::create_directories(logs, ec);
    SDL_setenv_unsafe("CC", "gcc", 1);
    SDL_setenv_unsafe("CXX", "g++", 1);
    SDL_setenv_unsafe("CMAKE_GENERATOR", "Unix Makefiles", 1);
    SDL_setenv_unsafe("CL", "/invalido", 1);
    SDL_setenv_unsafe("_CL_", "/invalido", 1);
    std::printf("hostile: CC=%s CMAKE_GENERATOR=%s CL=%s\n", SDL_getenv_unsafe("CC"),
                SDL_getenv_unsafe("CMAKE_GENERATOR"), SDL_getenv_unsafe("CL"));
    std::vector<std::string> extra = {"C:\\cygwin64\\bin"};
    for (const std::string &dir : extraToolDirs())
        extra.push_back(dir);
    std::printf("Cygwin folder first on PATH: %s (it has cygwin1.dll: %s)\n", extra[0].c_str(),
                posixRuntimeDir(extra[0]) ? "yes" : "no");
    const ChildEnvironment environment{extra, {}};

    const WindowsBuildTools tools = windowsBuildTools(environment, nullptr);
    std::printf("CMake: %s (%s, %s)\n", pathUtf8(tools.cmake.path).c_str(), tools.cmake.origin.c_str(),
                tools.cmake.version.c_str());
    std::printf("Ninja: %s (%s, %s)\n", pathUtf8(tools.ninja.path).c_str(), tools.ninja.origin.c_str(),
                tools.ninja.version.c_str());
    if (!tools.ready()) {
        std::printf("FAIL: CMake or Ninja not found\n");
        return 1;
    }
    const std::string cmake = pathUtf8(tools.cmake.path), ninja = pathUtf8(tools.ninja.path);
    ChildEnvironment base = environment;
    base.set.emplace_back("NINJA_STATUS", "[%f/%t] ");
    base.set.emplace_back("PYTHONUTF8", "1");
    const std::atomic<bool> never{false};
    const auto configure = [&](const char *name, const std::vector<std::string> &args) {
        ChildEnvironment child = base;
        const std::vector<std::string> command = withCompilerEnvironment(args, logs, child);
        const std::filesystem::path log = logs / (std::string(name) + "-configure.log");
        std::string error;
        const int code = runProcessLogged(command, child, log, never, error);
        std::printf("%s configure: exit %d%s%s (log: %s)\n", name, code, error.empty() ? "" : ", ", error.c_str(),
                    pathUtf8(log).c_str());
        return code == 0;
    };

    std::string adjust = pathUtf8(repo / "cmake" / "Dq8Recompiler.cmake");
    std::replace(adjust.begin(), adjust.end(), '\\', '/');
    std::string archives = pathUtf8(repo / "cmake" / "Dq8Archives.cmake");
    std::replace(archives.begin(), archives.end(), '\\', '/');
    const std::filesystem::path recompiler = build / "ps2recomp", game = build / "game";
    const bool recompilerOk = configure(
        "recompiler",
        configureArguments(recompiler,
                           {cmake, "-S", pathUtf8(repo / "thirdparty" / "PS2Recomp"), "-B", pathUtf8(recompiler), "-G",
                            "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DPS2X_BUILD_RUNTIME=OFF",
                            "-DPS2X_BUILD_STUDIO=OFF", "-DPS2X_BUILD_TEST=OFF",
                            "-DCMAKE_PROJECT_PS2Recomp_INCLUDE=" + adjust,
                            "-DCMAKE_PROJECT_INCLUDE_BEFORE=" + archives},
                           {}, cmake, ninja));
    const bool gameOk = configure(
        "game", configureArguments(game,
                                   {cmake, "-S", pathUtf8(repo), "-B", pathUtf8(game), "-G", "Ninja",
                                    "-DCMAKE_BUILD_TYPE=Release", "-DDQ8_LINK_GENERATED=ON", "-DDQ8_LINK_OVERLAYS=ON",
                                    "-DDQ8_GFX_ENABLE_SDLGPU=ON"},
                                   {}, cmake, ninja));
    for (const auto &[label, dir] : {std::pair<const char *, std::filesystem::path>{"recompiler", recompiler},
                                     std::pair<const char *, std::filesystem::path>{"game", game}}) {
        std::ifstream cache(dir / "CMakeCache.txt");
        for (std::string line; std::getline(cache, line);)
            if (line.starts_with("CMAKE_COMMAND:") || line.starts_with("CMAKE_MAKE_PROGRAM:") ||
                line.starts_with("CMAKE_C_COMPILER:") || line.starts_with("CMAKE_CXX_COMPILER:"))
                std::printf("%s cache %s\n", label, line.c_str());
    }
    std::ifstream gameLog(logs / "game-configure.log");
    const std::string gameText((std::istreambuf_iterator<char>(gameLog)), std::istreambuf_iterator<char>());
    std::printf("game configure found SDL3's GPU backend: %s\n",
                gameText.find("SDL3 GPU backend enabled") != std::string::npos ? "yes" : "no");
    const bool ok = recompilerOk && gameOk;
    std::printf("%s\n", ok ? "PASS: both configures ran with the tools the launcher picked"
                           : "FAIL: a configure did not finish");
    return ok ? 0 : 1;
}
#endif
} // namespace

// launcher_layout_tests.cpp: the logs, the workspace tidy and the build's clean-up.
void launcherLayoutTests();

int main(int argc, char **argv) try {
#if defined(_WIN32)
    // Some tests start a stand-in game that is no program. Windows would show a dialog for it and wait for a
    // click; this process and those it starts get the error instead.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#endif
    if (argc > 4 && std::strcmp(argv[1], "--pack-probe") == 0)
        return packProbe(argc, argv);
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
    if (argc > 3 && std::strcmp(argv[1], "--configure-probe") == 0)
        return configureProbe(argv[2], argv[3]);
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
    buildPathLimits();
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
    previousLog();
    childEnvironment();
    gitLongPaths();
    checkoutLibraries();
    launcherLayoutTests();
    movedDiscBuild();
    movedDiscRun();
    logFolders();
    oldLogsMoved();
    buildKeptAfterClearing();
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
    hdArtLocator();
    hdArtAppImageCopies();
    hdArtCopyOptional();
#if defined(_WIN32)
    hdArtLocatorHeldByReader();
#endif
#if defined(__linux__)
    hdArtGeneratorInUse();
#endif
    launcherHdArtState();
    hdMoviesPage();
    hdJobsTakeTurns();
    hdArtOutdated();
    packStatusOf();
    packCommands();
    packLines();
    packExitCodes();
    packTools();
    packJobs(argv[0]);
    programSearch();
    runtimeFolders();
    nativePrograms();
    cacheTools();
    freshConfigure();
    gameConfigureAvx2();
#if defined(_WIN32)
    buildTools();
    steeringVariables();
    batchPath();
#endif
    if (argc > 2) {
        manifestDefaults(utf8Path(argv[1]));
        packScript(utf8Path(argv[1]));
        frontEndRuns(argv[2]);
        playLogsWhereTheyWere(argv[2]);
        frontEndRelease(argv[2]);
    }
    std::puts("PASS: launcher hashing, ISO reader, JSON, progress, compile costs, versions, child processes and "
              "their environment, paths under a non-ASCII folder, the HD art locator");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
