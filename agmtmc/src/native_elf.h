/* The linker.
 *
 * The native backend of AGMtMC does not ask another linker for help: it
 * writes the executable itself. This is the file that knows the format.
 *
 * The executable is a normal dynamically linked program: it has an
 * interpreter, it imports the runtime library, and the dynamic linker of
 * the system resolves the imports when the program starts.
 */
#ifndef AGMTMC_NATIVE_ELF_H
#define AGMTMC_NATIVE_ELF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "x64.h"

/* A piece of data the program gives to the linker.
 *
 * The name is how the machine code refers to it. A writable piece lives
 * in the data segment, and a read only one in the read only segment. */
typedef struct {
    const char *name;
    const uint8_t *bytes;
    size_t len;
    size_t align;    /* the alignment inside the segment */
    int writable;
} ElfData;

typedef struct {
    /* The named data of the program: constants, strings and tables. */
    const ElfData *data;
    int ndata;
    /* The names the program imports. Every one of them gets a slot in the
     * global offset table and a stub in the procedure linkage table.
     *
     * The names the machine code refers to are joined to this list, so a
     * program may list a function before the code calls it, and the code
     * may call a function the program did not list. */
    const char *const *imports;
    int nimports;
    /* The shared libraries the program needs, and the path the loader
     * searches for them. */
    const char *const *needed;
    int nneeded;
    const char *runpath;
} ElfProgram;

/* Writes an executable.
 *
 * `code` is the machine code; `data` holds the tables the program writes
 * to, and `bss_size` the room that follows them. `entry` is the offset
 * of the entry point inside the machine code.
 *
 * The fixups of the assembler are resolved while the file is written: a
 * label becomes an address inside the machine code, a piece of data
 * becomes the address of that data, and an import becomes the address of
 * the stub that reaches it. A fixup of thirty two bits is a displacement
 * and a fixup of sixty four bits is an address. */
bool elf_write_executable(const char *path,
                           X64Asm *code,
                           const uint8_t *data, size_t data_len, size_t bss_size,
                           size_t entry,
                           const ElfProgram *prog,
                           char *err, size_t errlen);

#endif /* AGMTMC_NATIVE_ELF_H */
