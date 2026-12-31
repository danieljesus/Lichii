// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdio>
#include <cstdlib>
#include <cstring>

int SpirvReferenceImpl(int argc, char *argv[]);
int SpirvShaderRecompilerImpl(int argc, char *argv[]);

int main(int argc, char *argv[]) {
    // <program file> -n: the reference recompiler. Anything else goes to the shader recompiler,
    // which checks its arguments (dump_stage.h, ProgramArguments) and prints the usage.
    if (argc == 3 && (::strcmp(argv[2], "-n") == 0 || ::strcmp(argv[2], "--new") == 0)) {
        return SpirvReferenceImpl(argc, argv);
    }
    return SpirvShaderRecompilerImpl(argc, argv);
}
