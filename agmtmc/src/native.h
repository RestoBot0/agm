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
 * compilation fails. The typed tier is tried first; when the program
 * is in its subset it is written by that tier, and otherwise the
 * general tier below writes it. */
bool agmt_native_build(Program *prog, const char *out_path,
                        char *err, size_t errlen);

/* The typed tier of the native backend.
 *
 * A program whose every value has one static type (int, float, bool,
 * list of int or of float) is compiled with its locals in registers and
 * no boxing. Anything else is refused, and the general tier takes it.
 *
 * Returns 1 when the program was built, 0 when it is not in the typed
 * subset, and -1 when the file could not be written. */
int agmt_native_fast(Program *prog, const char *out_path, char *err, size_t errlen);

#endif /* AGMTMC_NATIVE_H */
