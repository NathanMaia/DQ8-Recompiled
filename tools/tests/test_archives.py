import bisect
from collections import namedtuple
import functools
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import tarfile
import unittest


REPO = Path(__file__).resolve().parents[2]
ARCHIVES = REPO / "thirdparty" / "archives"
MAX_BYTES = 50 * 1024 * 1024
LICENSE_NAME = re.compile(r"(LICEN[CS]E|COPYING)([._-].*)?", re.IGNORECASE)
REQUIRED_KEYS = {"name", "version", "file", "sha256", "url", "git", "tag", "license"}


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


source_check = load("source_check", REPO / "tools" / "check_source_distribution.py")
payload = load("payload", REPO / "tools" / "launcher" / "payload.py")
INDEX = json.loads((ARCHIVES / "index.json").read_text(encoding="utf-8"))
PACKAGES = {entry["name"]: entry for entry in INDEX["packages"]}

# Skipped while scanning for CMake files: VCS and cache folders, and _deps (fetched copies). The build
# folder at the root is skipped too, since it holds generated files.
SKIP_DIRS = {".git", "__pycache__", "_deps"}
# One CMake token per match: bracket comment, line comment, bracket argument, quoted argument, parenthesis,
# unquoted argument. Groups 2, 4, 5 and 6 tell the argument kinds apart; comments are matched and dropped.
TOKEN = re.compile(
    r'#\[(=*)\[.*?\]\1\]|#[^\n]*|\[(=*)\[(.*?)\]\2\]|"((?:\\.|[^"\\])*)"|([()])|((?:\\.|[^\s()#"\\])+)',
    re.S)
ESCAPES = {"n": "\n", "t": "\t", "r": "\r"}
Command = namedtuple("Command", "name args file line")
Declaration = namedtuple("Declaration", "name options file line")

# Where each package of the index is declared under a literal name, not ${...}. sdl3 is not a
# FetchContent package: payload.py pins and builds it, so no CMake file declares it.
EXPECTED_SITES = {
    "sse2neon": {"cmake/Dq8HostSimd.cmake", "thirdparty/PS2Recomp/CMakeLists.txt"},
    "toml11": {"cmake/Dq8Recompiler.cmake", "thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt"},
    "elfio": {"thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt"},
    "fmt": {"thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt"},
    "libdwarf": {"thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt"},
    "rabbitizer": {"thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt"},
    "nlohmann_json": {"thirdparty/PS2Recomp/ps2xAnalyzer/CMakeLists.txt"},
    "raylib": {"thirdparty/PS2Recomp/ps2xRuntime/CMakeLists.txt"},
    "glslang": {"cmake/Dq8Shaders.cmake"},
    "spirv_cross": {"cmake/Dq8Shaders.cmake"},
    "sdl3": set(),
}


class CMakeSyntaxError(ValueError):
    pass


def cmake_files():
    """Every CMakeLists.txt and *.cmake under the repository, except the build tree and local scratch files."""
    found = []
    for folder, dirs, files in os.walk(REPO):
        here = Path(folder)
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS and not (here == REPO and d in ("build", "_temp"))]
        found.extend(here / name for name in files if name == "CMakeLists.txt" or name.endswith(".cmake"))
    return sorted(found)


def unescape(text):
    return re.sub(r"\\(.)", lambda m: ESCAPES.get(m.group(1), m.group(1)), text, flags=re.S)


def tokenize(text, where):
    """(kind, value, line) per token; kind is 'open', 'close', 'word' (unquoted) or 'arg'. Comments are dropped.

    Any character the pattern does not cover is an error, never skipped.
    """
    breaks = [m.start() for m in re.finditer("\n", text)]
    tokens = []
    pos = 0
    while pos < len(text):
        if text[pos].isspace():
            pos += 1
            continue
        line = bisect.bisect_left(breaks, pos) + 1
        match = TOKEN.match(text, pos)
        if match is None:
            raise CMakeSyntaxError(f"{where}:{line}: texto que o parser não reconhece")
        pos = match.end()
        token = match.group(0)
        if token.startswith("#"):
            continue
        if match.group(2) is not None:
            value = match.group(3)
            tokens.append(("arg", value[1:] if value.startswith("\n") else value, line))
        elif match.group(4) is not None:
            tokens.append(("arg", unescape(match.group(4)), line))
        elif match.group(5) is not None:
            tokens.append(("open" if token == "(" else "close", token, line))
        else:
            tokens.append(("word", unescape(match.group(6)), line))
    return tokens


def parse_commands(text, where):
    """Every top-level command call. Parentheses are matched by depth; nested ones become arguments."""
    tokens = tokenize(text, where)
    commands = []
    i = 0
    while i < len(tokens):
        kind, name, line = tokens[i]
        if kind != "word" or i + 1 == len(tokens) or tokens[i + 1][0] != "open":
            raise CMakeSyntaxError(f"{where}:{line}: texto fora de um comando: {name!r}")
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
            raise CMakeSyntaxError(f"{where}:{line}: nome de comando inválido: {name!r}")
        args = []
        depth = 1
        i += 2
        while True:
            if i == len(tokens):
                raise CMakeSyntaxError(f"{where}:{line}: '{name}' sem ')' de fechamento")
            kind, value, _ = tokens[i]
            i += 1
            if kind == "close" and depth == 1:
                break
            if kind == "open":
                depth += 1
            elif kind == "close":
                depth -= 1
            args.append(value)
        commands.append(Command(name.lower(), args, where, line))
    return commands


def fetch_declarations(commands):
    """FetchContent_Declare calls: the name is the first argument, the options come in pairs."""
    found = []
    for cmd in commands:
        if cmd.name != "fetchcontent_declare":
            continue
        if not cmd.args:
            raise CMakeSyntaxError(f"{cmd.file}:{cmd.line}: FetchContent_Declare sem nome")
        name, rest = cmd.args[0], cmd.args[1:]
        if len(rest) % 2:
            raise CMakeSyntaxError(f"{cmd.file}:{cmd.line}: opção sem valor em FetchContent_Declare({name})")
        options = {}
        for key, value in zip(rest[::2], rest[1::2]):
            if key in options:
                raise CMakeSyntaxError(f"{cmd.file}:{cmd.line}: {key} repetido em FetchContent_Declare({name})")
            options[key] = value
        found.append(Declaration(name, options, cmd.file, cmd.line))
    return found


@functools.lru_cache(maxsize=None)
def project_commands():
    commands = []
    for path in cmake_files():
        text = path.read_text(encoding="utf-8", errors="replace")
        commands.extend(parse_commands(text, path.relative_to(REPO).as_posix()))
    return tuple(commands)


def literal_declarations():
    """The declarations whose name is written out; the ${...} one in Dq8Archives.cmake is left out."""
    return [decl for decl in fetch_declarations(project_commands()) if "${" not in decl.name]


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


# Per package: the expression that index.json must carry and, for each id in it, a member of the
# archive and a text from that member that shows the id. The texts are copied from the archives.
LICENSES = {
    "sse2neon": ("MIT", {
        "MIT": ("sse2neon-1.9.1/LICENSE", "Permission is hereby granted, free of charge"),
    }),
    "toml11": ("MIT", {
        "MIT": ("toml11-4.4.0/LICENSE", "Permission is hereby granted, free of charge"),
    }),
    "elfio": ("MIT", {
        "MIT": ("ELFIO-Release_3.12/LICENSE.txt", "Permission is hereby granted, free of charge"),
    }),
    "fmt": ("MIT AND (MIT OR CC0-1.0) AND BSD-3-Clause AND Python-2.0 AND LicenseRef-public-domain", {
        "MIT": ("fmt-12.1.0/LICENSE", "Permission is hereby granted, free of charge, to any person obtaining"),
        "CC0-1.0": ("fmt-12.1.0/support/cmake/JoinPaths.cmake", "SPDX-License-Identifier: (MIT OR CC0-1.0)"),
        "BSD-3-Clause": ("fmt-12.1.0/test/gtest/gtest/gtest-spi.h",
                         "Redistribution and use in source and binary forms, with or without"),
        "Python-2.0": ("fmt-12.1.0/doc/python-license.txt", "PYTHON SOFTWARE FOUNDATION LICENSE VERSION 2"),
        "LicenseRef-public-domain": ("fmt-12.1.0/include/fmt/format.h",
                                     "A public domain branchless UTF-8 decoder"),
    }),
    "libdwarf": ("LGPL-2.1-only AND GPL-2.0-only AND BSD-2-Clause AND BSD-3-Clause AND Apache-2.0 AND "
                 "LicenseRef-public-domain", {
        "LGPL-2.1-only": ("libdwarf-code-2.2.0/src/lib/libdwarf/LGPL.txt", "Version 2.1, February 1999"),
        "GPL-2.0-only": ("libdwarf-code-2.2.0/src/bin/dwarfdump/GPL.txt", "Version 2, June 1991"),
        "BSD-2-Clause": ("libdwarf-code-2.2.0/src/bin/dwarfgen/COPYING",
                         "by the two-clause BSD (FreeBSD) copyright."),
        "BSD-3-Clause": ("libdwarf-code-2.2.0/bugxml/bugrecord.py", "Neither the name of the example nor the"),
        "Apache-2.0": ("libdwarf-code-2.2.0/fuzz/fuzz_aranges.c", "Licensed under the Apache License, Version 2.0"),
        "LicenseRef-public-domain": ("libdwarf-code-2.2.0/configure.ac",
                                     "This code is public domain and can be freely used or copied."),
    }),
    "rabbitizer": ("MIT", {
        "MIT": ("rabbitizer-1.14.3/LICENSE", "Permission is hereby granted, free of charge"),
    }),
    "nlohmann_json": ("MIT AND Apache-2.0 AND CC0-1.0 AND BSD-3-Clause AND GPL-3.0-only AND "
                      "LicenseRef-public-domain", {
        "MIT": ("json-3.11.3/LICENSE.MIT", "MIT License"),
        "Apache-2.0": ("json-3.11.3/LICENSES/Apache-2.0.txt", "Version 2.0, January 2004"),
        "CC0-1.0": ("json-3.11.3/README.md", "which is licensed as [CC0-1.0]"),
        "BSD-3-Clause": ("json-3.11.3/LICENSES/BSD-3-Clause.txt",
                         "Redistribution and use in source and binary forms, with or without modification"),
        "GPL-3.0-only": ("json-3.11.3/LICENSES/GPL-3.0-only.txt", "Version 3, 29 June 2007"),
        "LicenseRef-public-domain": ("json-3.11.3/tests/thirdparty/Fuzzer/FuzzerSHA1.cpp",
                                     "placed in the public domain"),
    }),
    "raylib": ("Zlib AND MIT AND (MIT OR Unlicense) AND (Unlicense OR MIT-0) AND (WTFPL OR CC0-1.0) AND WTFPL "
               "AND (MIT OR CC0-1.0) AND Apache-2.0 AND BSD-3-Clause AND LGPL-2.1-or-later AND HPND "
               "AND LicenseRef-public-domain", {
        "Zlib": ("raylib-5.5/LICENSE", "Permission is granted to anyone to use this software for any purpose"),
        "MIT": ("raylib-5.5/src/external/qoi.h", "SPDX-License-Identifier: MIT"),
        "Unlicense": ("raylib-5.5/src/external/stb_image.h", "ALTERNATIVE B - Public Domain (www.unlicense.org)"),
        "MIT-0": ("raylib-5.5/src/external/dr_wav.h", "Choice of public domain or MIT-0"),
        "WTFPL": ("raylib-5.5/src/external/glad_gles2.h", "SPDX-License-Identifier: (WTFPL OR CC0-1.0) AND Apache-2.0"),
        "CC0-1.0": ("raylib-5.5/cmake/JoinPaths.cmake", "SPDX-License-Identifier: (MIT OR CC0-1.0)"),
        "Apache-2.0": ("raylib-5.5/src/external/glfw/deps/glad/vulkan.h", "SPDX-License-Identifier: Apache-2.0"),
        "BSD-3-Clause": ("raylib-5.5/src/external/glfw/deps/getopt.h",
                         "nor the names of contributors may be used"),
        "LGPL-2.1-or-later": ("raylib-5.5/src/external/glfw/deps/mingw/dinput.h",
                              "version 2.1 of the License, or (at your option) any later version"),
        "HPND": ("raylib-5.5/src/external/dirent.h", "documentation for any purpose is hereby granted without fee"),
        "LicenseRef-public-domain": ("raylib-5.5/src/external/glfw/deps/mingw/_mingw_dxhelper.h",
                                     "placed in the Public Domain"),
    }),
    "glslang": ("BSD-3-Clause AND BSD-2-Clause AND MIT AND Apache-2.0 AND GPL-3.0-or-later WITH "
                "Bison-exception-2.2 AND LicenseRef-NVIDIA-preprocessor", {
        "BSD-3-Clause": ("glslang-15.4.0/LICENSE.txt", "Neither the name of 3Dlabs Inc. Ltd. nor the names of its"),
        "BSD-2-Clause": ("glslang-15.4.0/LICENSE.txt", "2-Clause BSD License"),
        "MIT": ("glslang-15.4.0/LICENSE.txt", "The MIT License"),
        "Apache-2.0": ("glslang-15.4.0/LICENSE.txt", "Licensed under the Apache License, Version 2.0"),
        "GPL-3.0-or-later": ("glslang-15.4.0/LICENSE.txt", '"or any later version" applies to it'),
        "Bison-exception-2.2": ("glslang-15.4.0/LICENSE.txt",
                                "This special exception was added by the Free Software Foundation in version"),
        "LicenseRef-NVIDIA-preprocessor": ("glslang-15.4.0/LICENSE.txt", "Copyright (c) 2002, NVIDIA Corporation."),
    }),
    "spirv_cross": ("Apache-2.0 AND (Apache-2.0 OR MIT) AND MIT AND CC-BY-4.0 AND LicenseRef-KhronosFreeUse", {
        "Apache-2.0": ("SPIRV-Cross-vulkan-sdk-1.4.321.0/LICENSE", "Version 2.0, January 2004"),
        "MIT": ("SPIRV-Cross-vulkan-sdk-1.4.321.0/LICENSES/MIT.txt", "Permission is hereby granted, free of charge"),
        "CC-BY-4.0": ("SPIRV-Cross-vulkan-sdk-1.4.321.0/LICENSES/CC-BY-4.0.txt",
                      "Creative Commons Attribution 4.0 International"),
        "LicenseRef-KhronosFreeUse": ("SPIRV-Cross-vulkan-sdk-1.4.321.0/LICENSES/LicenseRef-KhronosFreeUse.txt",
                                      "Copyright (c) 2014-2020 The Khronos Group Inc."),
    }),
    "sdl3": ("Zlib AND MIT AND Apache-2.0 AND BSD-3-Clause AND (GPL-3.0-only OR BSD-3-Clause OR LicenseRef-HIDAPI) "
             "AND SunPro AND HPND AND Unlicense AND BSL-1.0 AND Unicode-3.0 AND CC-BY-4.0 "
             "AND LicenseRef-public-domain", {
        "Zlib": ("SDL3-3.4.16/LICENSE.txt", "Permission is granted to anyone to use this software for any purpose"),
        "MIT": ("SDL3-3.4.16/include/SDL3/SDL_opengles2_gl2.h", "SPDX-License-Identifier: MIT"),
        "Apache-2.0": ("SDL3-3.4.16/include/SDL3/SDL_egl.h", "SPDX-License-Identifier: Apache-2.0"),
        "BSD-3-Clause": ("SDL3-3.4.16/src/hidapi/LICENSE-bsd.txt",
                         "Neither the name of Signal 11 Software nor the names of its"),
        "GPL-3.0-only": ("SDL3-3.4.16/src/hidapi/LICENSE-gpl3.txt", "Version 3, 29 June 2007"),
        "LicenseRef-HIDAPI": ("SDL3-3.4.16/src/hidapi/LICENSE-orig.txt",
                              "This software may be used by anyone for any reason so"),
        "SunPro": ("SDL3-3.4.16/src/libm/e_atan2.c", "Developed at SunPro, a Sun Microsystems, Inc. business."),
        "HPND": ("SDL3-3.4.16/src/video/x11/xsettings-client.c",
                 "documentation for any purpose is hereby granted without fee"),
        "Unlicense": ("SDL3-3.4.16/src/video/miniz.h",
                      "This is free and unencumbered software released into the public domain."),
        "BSL-1.0": ("SDL3-3.4.16/cmake/GetGitRevisionDescription.cmake", "SPDX-License-Identifier: BSL-1.0"),
        "Unicode-3.0": ("SDL3-3.4.16/build-scripts/casefolding.txt",
                        "For terms of use, see https://www.unicode.org/terms_of_use.html"),
        "CC-BY-4.0": ("SDL3-3.4.16/build-scripts/wikiheaders.pl",
                      "Creative Commons Attribution 4.0 International (CC BY 4.0)"),
        "LicenseRef-public-domain": ("SDL3-3.4.16/examples/README.md",
                                     "All code in the examples directory is considered public domain!"),
    }),
}


class IndexTests(unittest.TestCase):
    def test_entries_have_required_fields(self):
        for name, entry in PACKAGES.items():
            with self.subTest(name=name):
                self.assertTrue(REQUIRED_KEYS <= set(entry), REQUIRED_KEYS - set(entry))
                self.assertRegex(entry["sha256"], r"^[0-9a-f]{64}$")
                self.assertTrue(entry["url"].startswith("https://"))
                self.assertTrue(entry["git"].startswith("https://"))
                self.assertTrue(entry["license"].strip())

    def test_only_the_repacked_archives_are_marked_modified(self):
        repacked = {"raylib", "sdl3"}
        for name, entry in PACKAGES.items():
            with self.subTest(name=name):
                if name in repacked:
                    self.assertIs(entry["modified"], True)
                    self.assertIn("-trimmed", entry["file"])
                    self.assertRegex(entry["original_sha256"], r"^[0-9a-f]{64}$")
                else:
                    self.assertNotIn("modified", entry)
                    self.assertNotIn("original_sha256", entry)

    def test_index_and_directory_list_the_same_files(self):
        on_disk = {path.name for path in ARCHIVES.iterdir() if path.is_file()} - {"index.json", "README.md"}
        listed = [entry["file"] for entry in INDEX["packages"]]
        self.assertEqual(len(listed), len(set(listed)))
        self.assertEqual(on_disk, set(listed))

    def test_hashes_and_size_match_the_files(self):
        for entry in INDEX["packages"]:
            path = ARCHIVES / entry["file"]
            with self.subTest(file=entry["file"]):
                self.assertEqual(sha256(path), entry["sha256"])
                self.assertLessEqual(path.stat().st_size, MAX_BYTES)

    def test_allowlist_has_exactly_the_archives(self):
        expected = {"thirdparty/archives/" + entry["file"]: entry["sha256"] for entry in INDEX["packages"]}
        actual = {name: digest for name, digest in source_check.ALLOWED_PAYLOADS.items()
                  if name.startswith("thirdparty/archives/")}
        self.assertEqual(actual, expected)


class ArchiveContentTests(unittest.TestCase):
    def test_each_archive_has_a_license_file_inside(self):
        for entry in INDEX["packages"]:
            with self.subTest(file=entry["file"]):
                with tarfile.open(ARCHIVES / entry["file"], "r:gz") as archive:
                    licenses = [member for member in archive.getmembers()
                                if member.isfile() and member.size > 0
                                and len(member.name.split("/")) == 2
                                and LICENSE_NAME.fullmatch(member.name.split("/")[1])]
                self.assertTrue(licenses)

    def test_sdl3_has_no_third_party_recordings(self):
        # test/sample.wav (Will Provost's song) and test/sword.wav (freesound, CC BY) were removed.
        with tarfile.open(ARCHIVES / PACKAGES["sdl3"]["file"], "r:gz") as archive:
            names = set(archive.getnames())
        self.assertIn("SDL3-3.4.16/test/LICENSE.txt", names)
        self.assertNotIn("SDL3-3.4.16/test/sample.wav", names)
        self.assertNotIn("SDL3-3.4.16/test/sword.wav", names)

    def test_raylib_has_no_examples_or_projects(self):
        with tarfile.open(ARCHIVES / PACKAGES["raylib"]["file"], "r:gz") as archive:
            names = archive.getnames()
        self.assertIn("raylib-5.5", names)
        self.assertIn("raylib-5.5/LICENSE", names)
        self.assertTrue(any(name.startswith("raylib-5.5/src/") for name in names))
        for name in names:
            parts = name.split("/")
            self.assertFalse(len(parts) > 1 and parts[1] in {"examples", "projects"}, name)


class LicenseTests(unittest.TestCase):
    def test_table_covers_every_package(self):
        self.assertEqual(set(LICENSES), set(PACKAGES))

    def test_index_license_is_the_table_expression(self):
        for name, (expression, _) in LICENSES.items():
            with self.subTest(name=name):
                self.assertEqual(PACKAGES[name]["license"], expression)

    def test_expression_ids_are_the_table_keys(self):
        for name, (expression, proofs) in LICENSES.items():
            with self.subTest(name=name):
                words = re.findall(r"[A-Za-z0-9][A-Za-z0-9.+-]*", expression)
                ids = {word for word in words if word not in {"AND", "OR", "WITH"}}
                self.assertEqual(ids, set(proofs))

    def test_each_id_has_its_member_and_text_inside_the_archive(self):
        for name, (_, proofs) in LICENSES.items():
            with self.subTest(name=name):
                wanted = {member for member, _ in proofs.values()}
                texts = {}
                with tarfile.open(ARCHIVES / PACKAGES[name]["file"], "r:gz") as archive:
                    for member in archive:
                        if member.name in wanted and member.isfile():
                            data = archive.extractfile(member).read()
                            texts[member.name] = data.decode("utf-8", errors="replace")
                for lid, (member, snippet) in proofs.items():
                    with self.subTest(id=lid):
                        self.assertIn(member, texts)
                        self.assertIn(snippet, texts[member])


class PinnedVersionTests(unittest.TestCase):
    def test_sdl3_matches_launcher_payload(self):
        entry = PACKAGES["sdl3"]
        version, url, digest = payload.SDL3
        copy_name, copy_digest = payload.SDL3_COPY
        self.assertEqual(entry["version"], version)
        self.assertEqual(entry["url"], url)
        self.assertEqual(entry["original_sha256"], digest)
        self.assertEqual(entry["file"], copy_name)
        self.assertEqual(entry["sha256"], copy_digest)
        self.assertEqual(sha256(ARCHIVES / entry["file"]), copy_digest)
        self.assertEqual(entry["tag"], "release-" + version)

class CMakeDeclarationTests(unittest.TestCase):
    def test_scan_reads_the_project_cmake_files(self):
        files = {path.relative_to(REPO).as_posix() for path in cmake_files()}
        self.assertIn("CMakeLists.txt", files)
        self.assertIn("cmake/Dq8Archives.cmake", files)
        self.assertIn("thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt", files)
        self.assertFalse([name for name in files if name.startswith("build/")])

    def test_literal_declarations_match_the_index_git_and_tag(self):
        # Rule 1: every literal declaration of an index package has the index's repository and tag.
        for decl in literal_declarations():
            if decl.name not in PACKAGES:
                continue
            entry = PACKAGES[decl.name]
            with self.subTest(name=decl.name, where=f"{decl.file}:{decl.line}"):
                self.assertEqual(decl.options.get("GIT_REPOSITORY"), entry["git"])
                self.assertEqual(decl.options.get("GIT_TAG"), entry["tag"])

    def test_declaring_files_are_exactly_the_expected_sites(self):
        # Rule 2: for each package, the files with a literal declaration are the table's, no more, no less.
        self.assertEqual(set(EXPECTED_SITES), set(PACKAGES))
        literal = literal_declarations()
        for name in PACKAGES:
            with self.subTest(name=name):
                sites = {decl.file for decl in literal if decl.name == name}
                self.assertEqual(sites, EXPECTED_SITES[name])

    def test_literal_declarations_outside_thirdparty_name_index_packages(self):
        # Rule 3: a literal declaration in project code, outside thirdparty/, names an index package.
        for decl in literal_declarations():
            if decl.file.startswith("thirdparty/"):
                continue
            with self.subTest(name=decl.name, where=f"{decl.file}:{decl.line}"):
                self.assertIn(decl.name, PACKAGES)

    def test_dynamic_names_only_in_archives_cmake(self):
        # Rule 4: a name built from a variable is only allowed in cmake/Dq8Archives.cmake.
        for decl in fetch_declarations(project_commands()):
            if "${" in decl.name:
                with self.subTest(where=f"{decl.file}:{decl.line}"):
                    self.assertEqual(decl.file, "cmake/Dq8Archives.cmake")

    def test_archives_cmake_cites_index_and_has_no_literal_source(self):
        values = [arg for cmd in project_commands() if cmd.file == "cmake/Dq8Archives.cmake" for arg in cmd.args]
        self.assertTrue(any("index.json" in value for value in values))
        for value in values:
            with self.subTest(value=value):
                self.assertNotRegex(value, r"https?://")
                self.assertNotRegex(value, r"(?<![0-9A-Fa-f])[0-9A-Fa-f]{64}(?![0-9A-Fa-f])")

    def test_packages_without_literal_declaration_are_named_in_cmake_dir(self):
        # Rule 5: a package with no literal declaration is at least named as an argument in cmake/.
        literal = {decl.name for decl in literal_declarations()}
        named = {arg for cmd in project_commands() if cmd.file.startswith("cmake/") for arg in cmd.args}
        for name in PACKAGES:
            if name == "sdl3" or name in literal:
                continue
            with self.subTest(name=name):
                self.assertIn(name, named)


CPP_TOKEN = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
# The files that declare packages. Each reads cmake/Dq8Archives.cmake before its first FetchContent_Declare.
ARCHIVES_READ_FIRST = ["CMakeLists.txt", "cmake/Dq8HostSimd.cmake", "cmake/Dq8Recompiler.cmake", "cmake/Dq8Shaders.cmake"]


def without_cpp_comments(text):
    """The C++ source with its // and /* */ comments blanked out. String and character literals stay whole."""
    return CPP_TOKEN.sub(lambda m: " " if m.group(0).startswith(("//", "/*")) else m.group(0), text)


def archives_module_lines(file):
    """The lines of the include() calls in file that read Dq8Archives.cmake."""
    return [cmd.line for cmd in project_commands()
            if cmd.file == file and cmd.name == "include"
            and any(re.search(r"(^|/)Dq8Archives\.cmake$", arg) for arg in cmd.args)]


def command_lines(file, name, first_arg):
    """The lines of the calls of name in file whose first argument is first_arg."""
    return [cmd.line for cmd in project_commands()
            if cmd.file == file and cmd.name == name and cmd.args[:1] == [first_arg]]


class ArchivesIncludeTests(unittest.TestCase):
    def test_each_declaring_file_reads_the_archives_module_first(self):
        for file in ARCHIVES_READ_FIRST:
            with self.subTest(file=file):
                includes = archives_module_lines(file)
                self.assertTrue(includes)
                declared = [cmd.line for cmd in project_commands()
                            if cmd.file == file and cmd.name == "fetchcontent_declare"]
                if declared:
                    self.assertLess(min(includes), min(declared))

    def test_the_top_level_reads_it_before_host_simd_and_ps2recomp(self):
        includes = archives_module_lines("CMakeLists.txt")
        self.assertTrue(includes)
        for name, first_arg in [("include", "cmake/Dq8HostSimd.cmake"),
                                ("add_subdirectory", "thirdparty/PS2Recomp")]:
            with self.subTest(command=f"{name}({first_arg})"):
                lines = command_lines("CMakeLists.txt", name, first_arg)
                self.assertTrue(lines)
                self.assertLess(min(includes), min(lines))

    def test_the_launcher_passes_the_archives_module_before_the_project(self):
        path = REPO / "tools" / "launcher" / "launcher_pipeline.cpp"
        source = without_cpp_comments(path.read_text(encoding="utf-8", errors="replace"))
        self.assertIn('repo / "cmake" / "Dq8Archives.cmake"', source)
        self.assertIn('"-DCMAKE_PROJECT_INCLUDE_BEFORE=" + archives', source)


class CMakeParserTests(unittest.TestCase):
    def declarations(self, text):
        return fetch_declarations(parse_commands(text, "mutant.cmake"))

    def test_comment_with_paren_before_a_wrong_git_tag_does_not_end_the_call(self):
        (decl,) = self.declarations(
            "FetchContent_Declare(toml11\n"
            "    GIT_REPOSITORY https://github.com/ToruNiina/toml11.git\n"
            "    # pinned here (see index) ) this is not the tag\n"
            "    GIT_TAG v4.3.0)\n")
        self.assertEqual(decl.name, "toml11")
        self.assertEqual(decl.options["GIT_TAG"], "v4.3.0")

    def test_space_between_command_and_paren_is_still_a_call(self):
        (decl,) = self.declarations("FetchContent_Declare (toml11 GIT_TAG v4.3.0)\n")
        self.assertEqual((decl.name, decl.options["GIT_TAG"]), ("toml11", "v4.3.0"))

    def test_lowercase_command_is_still_a_call(self):
        (decl,) = self.declarations("fetchcontent_declare(toml11 GIT_TAG v4.3.0)\n")
        self.assertEqual((decl.name, decl.options["GIT_TAG"]), ("toml11", "v4.3.0"))

    def test_quoted_bracket_and_comment_forms(self):
        (decl,) = self.declarations(
            "#[==[ ) GIT_TAG nope ]==]\n"
            'FetchContent_Declare(raylib GIT_REPOSITORY "https://github.com/raysan5/raylib.git" '
            "GIT_TAG [[5.5]] # ) trailing\n"
            ")\n")
        self.assertEqual(decl.options, {"GIT_REPOSITORY": "https://github.com/raysan5/raylib.git", "GIT_TAG": "5.5"})

    def test_unclosed_call_raises(self):
        with self.assertRaises(CMakeSyntaxError):
            self.declarations("FetchContent_Declare(toml11 GIT_TAG v4.4.0\n")

    def test_option_without_value_raises(self):
        with self.assertRaises(CMakeSyntaxError):
            self.declarations("FetchContent_Declare(toml11 GIT_REPOSITORY x GIT_TAG)\n")

    def test_unterminated_quote_raises(self):
        with self.assertRaises(CMakeSyntaxError):
            self.declarations('FetchContent_Declare(toml11 GIT_TAG "v4.4.0)\n')


if __name__ == "__main__":
    unittest.main()
