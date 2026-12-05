#pragma once
// The simpbuild exe's commands. argv here starts after the command name; UTF-8.
#include "sb/base.h"

namespace sb {

int cmd_cc(int argc, char** argv);      // simpbuild cc [--root=<dir>] <compiler> <args...>     (DESIGN.md §2)
int cmd_run(int argc, char** argv);     // simpbuild run [--] <command...>                       (DESIGN.md §6)
int cmd_stats(int argc, char** argv);   // simpbuild stats
int cmd_clear(int argc, char** argv);   // simpbuild clear
int cmd_trim(int argc, char** argv);    // simpbuild trim [--max-size <size>]
int cmd_config(int argc, char** argv);  // simpbuild config: cache dir, size limit, slots, root of the cwd, toolchain
int cmd_serve(int argc, char** argv);   // simpbuild serve [--detach | --stop | --status]               (DESIGN.md §9.3)
int cmd_build(int argc, char** argv);   // simpbuild build [options] [targets...]                      (DESIGN.md §10)

}   // namespace sb
