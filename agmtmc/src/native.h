/* The native backend of AGMtMC.
 *
 * The backend turns the abstract syntax tree of a program into machine
 * code and writes an executable that runs it. Nothing of the bytecode
 * machine takes part in the run: the program is machine code from the
 * first instruction to the last.
 */
#ifndef AGMTMC_NATIVE_H
#define AGMTMC_NATIVE_H

#include <stdbool.h>
#include <stddef.h>

#include "agmtmc.h"

/* Compiles a program into a native executable.
 *
 * `out_path` is the file to write. `err` receives the reason when the
 * compilation fails. */
bool agmt_native_build(Program *prog, const char *out_path,
                        char *err, size_t errlen);

#endif /* AGMTMC_NATIVE_H */
