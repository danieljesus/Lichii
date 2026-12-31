// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include "shader_recompiler/stage.h"

/// The stage a short name gives: the suffix the emulator puts on a program dump (vs, tc, te, gs,
/// fs, cs, va), or the stage spelled out.
[[nodiscard]] inline std::optional<Shader::Stage> StageFromName(std::string_view name) {
    if (name == "vs" || name == "vertex") {
        return Shader::Stage::VertexB;
    }
    if (name == "va" || name == "vertex-a") {
        return Shader::Stage::VertexA;
    }
    if (name == "tc" || name == "tess-control") {
        return Shader::Stage::TessellationControl;
    }
    if (name == "te" || name == "tess-eval") {
        return Shader::Stage::TessellationEval;
    }
    if (name == "gs" || name == "geometry") {
        return Shader::Stage::Geometry;
    }
    if (name == "fs" || name == "fragment") {
        return Shader::Stage::Fragment;
    }
    if (name == "cs" || name == "compute") {
        return Shader::Stage::Compute;
    }
    return std::nullopt;
}

/// The stage of a program dump the emulator wrote: it names them <program>_<hash>_<suffix>.ash.
[[nodiscard]] inline std::optional<Shader::Stage> StageFromDumpPath(std::string_view path) {
    constexpr std::string_view extension = ".ash";
    if (!path.ends_with(extension)) {
        return std::nullopt;
    }
    path.remove_suffix(extension.size());
    const size_t separator = path.find_last_of('_');
    if (separator == std::string_view::npos) {
        return std::nullopt;
    }
    return StageFromName(path.substr(separator + 1));
}

/// The stage to translate a program file as: --stage when given, else the dump's suffix. Prints
/// why and returns nothing when neither names one, instead of translating as some other stage.
[[nodiscard]] inline std::optional<Shader::Stage> ProgramStage(std::string_view path,
                                                               const char* stage_option) {
    if (stage_option) {
        if (const auto stage = StageFromName(stage_option)) {
            return stage;
        }
        std::fprintf(stderr, "unknown stage %s: use vs, tc, te, gs, fs, cs or va\n",
                     stage_option);
        return std::nullopt;
    }
    if (const auto stage = StageFromDumpPath(path)) {
        return stage;
    }
    if (path.ends_with("_uk.ash")) {
        std::fprintf(stderr,
                     "%.*s: a task or mesh program (suffix uk), which these tools can't translate\n",
                     static_cast<int>(path.size()), path.data());
        return std::nullopt;
    }
    std::fprintf(stderr,
                 "%.*s: no stage: name the file as the emulator dumps it "
                 "(<program>_<hash>_fs.ash, for example) or pass --stage\n",
                 static_cast<int>(path.size()), path.data());
    return std::nullopt;
}

/// What maxwell-ir and maxwell-spirv take: the program file first, then nothing or "--stage <name>".
inline constexpr const char* ProgramUsage =
    "usage: %s <program file> [--stage vs|tc|te|gs|fs|cs|va]\n"
    "The stage comes from the dump's name (<program>_<hash>_fs.ash) unless --stage gives it.\n"
    "Task and mesh dumps (suffix uk) can't be translated.\n";

/// Checks the arguments against ProgramUsage. On success `stage_option` is --stage's value, or null.
[[nodiscard]] inline bool ProgramArguments(int argc, char* argv[], const char*& stage_option) {
    stage_option = nullptr;
    if (argc < 2 || argv[1][0] == '-') {
        return false;
    }
    if (argc == 4 && std::strcmp(argv[2], "--stage") == 0) {
        stage_option = argv[3];
        return true;
    }
    return argc == 2;
}
