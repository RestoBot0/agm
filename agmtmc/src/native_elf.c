/* The ELF writer. See native_elf.h for the interface.
 *
 * The file is laid out like this. Every segment starts at a page boundary
 * of the file, and the address of a segment is the base address plus its
 * file offset, so the loader can map the file without moving anything.
 *
 *   0x400000   the ELF header, the program headers and the interpreter
 *   0x401000   .text       the machine code and the procedure linkage stubs
 *   0x402000   .rodata     the constants and the strings
 *   0x403000   .data       the globals, the tables of the dynamic linker
 *
 * The dynamic linker of the system reads the program headers and the
 * dynamic section, resolves the imports and starts the program at the
 * entry point. Nothing else is needed: no external linker, no external
 * assembler.
 */
#include "native_elf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ET_EXEC 2
#define EM_X86_64 62
#define EV_CURRENT 1
#define ELFCLASS64 2
#define ELFDATA2LSB 1

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define PT_PHDR 6

#define PF_X 1
#define PF_W 2
#define PF_R 4

#define SHT_PROGBITS 1
#define SHT_SYMTAB 2
#define SHT_DYNSYM 11
#define SHT_STRTAB 3
#define SHT_RELA 4
#define SHT_HASH 5
#define SHT_DYNAMIC 6

#define SHF_WRITE 1
#define SHF_ALLOC 2
#define SHF_EXECINSTR 4

#define SHN_UNDEF 0

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_PLTGOT 3
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_BIND_NOW 24
#define DT_RUNPATH 29
#define DT_FLAGS 30

#define DF_BIND_NOW 0x8

#define R_X86_64_JUMP_SLOT 7

#define PAGE 0x1000
#define BASE 0x400000

#define ELF_HDR_SIZE 64
#define PHDR_SIZE 56
#define SHDR_SIZE 64

/* The size of one procedure linkage stub. The stub jumps through a slot
 * of the global offset table; the dynamic linker fills the slot. */
#define PLT_STUB 16

#define INTERP_PATH "/lib64/ld-linux-x86-64.so.2"

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64_Shdr;

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

/* A growable byte buffer. */
typedef struct {
    uint8_t *p;
    size_t len, cap;
} Buf;

static void buf_need(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + extra) cap *= 2;
    b->p = realloc(b->p, cap);
    if (!b->p) abort();
    b->cap = cap;
}

static void buf_bytes(Buf *b, const void *p, size_t n) {
    buf_need(b, n);
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

/* The hash of a name, the way the system hash table wants it. */
static uint32_t elf_hash(const char *name) {
    uint32_t h = 0, g;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h = (h << 4) + *p;
        g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

/* The names the program imports.
 *
 * The names come from two places: the symbols the machine code names that
 * the program does not define, and the list the program hands over. The
 * two are joined, so that the code can call a function the program lists
 * and the program can ask for a function the code does not call yet.
 *
 * The table `map` says, for every symbol of the assembler, the import it
 * belongs to. It is -1 for the symbols the program defines. */
static char **collect_imports(X64Asm *code, const ElfProgram *prog,
                              int *out_n, int **out_map) {
    int nsym = x64_symbol_count(code);
    int nprog = prog ? prog->nimports : 0;
    char **names = calloc((size_t)(nsym + nprog + 1), sizeof(char *));
    int *map = calloc((size_t)(nsym ? nsym : 1), sizeof(int));
    if (!names || !map) abort();
    int n = 0;
    for (int i = 0; i < nsym; i++) {
        const char *s = x64_symbol(code, i);
        if (!s) { map[i] = -1; continue; }
        if (x64_data_index(code, s) >= 0) { map[i] = -1; continue; }
        map[i] = n;
        names[n] = strdup(s);
        if (!names[n]) abort();
        n++;
    }
    for (int i = 0; i < nprog; i++) {
        int seen = 0;
        for (int j = 0; j < n; j++)
            if (strcmp(names[j], prog->imports[i]) == 0) { seen = 1; break; }
        if (seen) continue;
        names[n] = strdup(prog->imports[i]);
        if (!names[n]) abort();
        n++;
    }
    *out_n = n;
    *out_map = map;
    return names;
}

bool elf_write_executable(const char *path,
                           X64Asm *code,
                           const uint8_t *data, size_t data_len, size_t bss_size,
                           size_t entry,
                           const ElfProgram *prog,
                           char *err, size_t errlen) {
    if (!code || !prog) {
        snprintf(err, errlen, "the linker was given nothing to write");
        return false;
    }

    int nimports = 0;
    int *sym_import = NULL;
    char **imports = collect_imports(code, prog, &nimports, &sym_import);
    int nneeded = prog->nneeded;

    /* The machine code. */
    size_t text_len = 0;
    x64_data(code, &text_len);

    /* The named data. The read only pieces go into their own segment,
     * the writable ones after the tables the program writes to. */
    int ndata = prog->ndata;
    size_t *item_off = calloc((size_t)(ndata ? ndata : 1), sizeof(size_t));
    if (!item_off) abort();
    size_t rodata_len = 0;
    size_t wdata_len = 0;
    for (int i = 0; i < ndata; i++) {
        size_t align = prog->data[i].align ? prog->data[i].align : 1;
        if (prog->data[i].writable) {
            wdata_len = align_up(wdata_len, align);
            item_off[i] = wdata_len;
            wdata_len += prog->data[i].len;
        } else {
            rodata_len = align_up(rodata_len, align);
            item_off[i] = rodata_len;
            rodata_len += prog->data[i].len;
        }
    }

    /* The dynamic string table. */
    Buf strtab;
    memset(&strtab, 0, sizeof(strtab));
    buf_bytes(&strtab, "", 1);
    uint32_t *import_off = calloc((size_t)(nimports ? nimports : 1), sizeof(uint32_t));
    uint32_t *needed_off = calloc((size_t)(nneeded ? nneeded : 1), sizeof(uint32_t));
    if (!import_off || !needed_off) abort();
    for (int i = 0; i < nimports; i++) {
        import_off[i] = (uint32_t)strtab.len;
        buf_bytes(&strtab, imports[i], strlen(imports[i]) + 1);
    }
    for (int i = 0; i < nneeded; i++) {
        needed_off[i] = (uint32_t)strtab.len;
        buf_bytes(&strtab, prog->needed[i], strlen(prog->needed[i]) + 1);
    }
    int has_runpath = prog->runpath && prog->runpath[0];
    uint32_t runpath_off = 0;
    if (has_runpath) {
        runpath_off = (uint32_t)strtab.len;
        buf_bytes(&strtab, prog->runpath, strlen(prog->runpath) + 1);
    }

    /* The procedure linkage stubs: one per import. */
    size_t plt_size = (size_t)nimports * PLT_STUB;
    size_t text_total = text_len + plt_size;

    /* The global offset table: three reserved entries, then one slot per
     * import. */
    size_t got_size = align_up(24 + (size_t)nimports * 8, 8);

    /* The dynamic symbol table and the relocation table. */
    size_t sym_size = (size_t)(nimports + 1) * 24;
    size_t rela_size = (size_t)nimports * 24;

    /* The hash table. */
    int nbucket = 1;
    while ((size_t)nbucket < (size_t)(nimports + 1)) nbucket *= 2;
    size_t hash_size = 8 + (size_t)nbucket * 4 + (size_t)(nimports + 1) * 4;

    /* The dynamic section: one entry per library, then the entries that
     * describe the tables, then the terminator. */
    size_t dyn_entries = (size_t)nneeded + (has_runpath ? 16 : 15);
    size_t dyn_size = dyn_entries * 16;

    /* The layout of the writable segment. */
    size_t off_userdata = 0;
    size_t off_named = align_up(off_userdata + data_len, 8);
    size_t off_dynstr = align_up(off_named + wdata_len, 8);
    size_t off_dynsym = align_up(off_dynstr + strtab.len, 8);
    size_t off_hash = off_dynsym + sym_size;
    size_t off_rela = off_hash + hash_size;
    size_t off_got = off_rela + rela_size;
    size_t off_dynamic = off_got + got_size;
    size_t data_total = off_dynamic + dyn_size;

    /* The number of program headers: the program header table itself, the
     * interpreter, the loadable segments and the dynamic section. */
    int nphdr = rodata_len > 0 ? 6 : 5;

    /* The file offsets. The headers come first, then the interpreter, and
     * every segment starts at a page boundary. */
    size_t headers_end = ELF_HDR_SIZE + (size_t)nphdr * PHDR_SIZE +
                         strlen(INTERP_PATH) + 1;
    size_t text_off = align_up(headers_end, PAGE);
    size_t rodata_off = 0;
    size_t data_off;
    if (rodata_len > 0) {
        rodata_off = align_up(text_off + text_total, PAGE);
        data_off = align_up(rodata_off + rodata_len, PAGE);
    } else {
        data_off = align_up(text_off + text_total, PAGE);
    }

    uint64_t addr_text = BASE + text_off;
    uint64_t addr_rodata = BASE + rodata_off;
    uint64_t addr_data = BASE + data_off;
    uint64_t addr_dynstr = addr_data + off_dynstr;
    uint64_t addr_dynsym = addr_data + off_dynsym;
    uint64_t addr_hash = addr_data + off_hash;
    uint64_t addr_rela = addr_data + off_rela;
    uint64_t addr_got = addr_data + off_got;
    uint64_t addr_dynamic = addr_data + off_dynamic;

    /* The stubs. Each one jumps through its slot in the global offset
     * table; the dynamic linker fills the slot. */
    uint8_t *plt = calloc(plt_size ? plt_size : 1, 1);
    uint8_t *got = calloc(got_size ? got_size : 1, 1);
    uint8_t *symtab = calloc(sym_size ? sym_size : 1, 1);
    uint8_t *hashtab = calloc(hash_size ? hash_size : 1, 1);
    uint8_t *rela = calloc(rela_size ? rela_size : 1, 1);
    if (!plt || !got || !symtab || !hashtab || !rela) abort();

    for (int i = 0; i < nimports; i++) {
        uint8_t *stub = plt + (size_t)i * PLT_STUB;
        stub[0] = 0xff;   /* jmp */
        stub[1] = 0x25;   /* through a pointer */
        uint64_t slot = addr_got + 24 + (uint64_t)i * 8;
        uint64_t next = addr_text + text_len + (uint64_t)i * PLT_STUB + 6;
        put32(stub + 2, (uint32_t)(int32_t)(int64_t)(slot - next));
    }

    /* The dynamic symbol table: the imports, undefined. */
    for (int i = 0; i < nimports; i++) {
        uint8_t *s = symtab + (size_t)(i + 1) * 24;
        put32(s, import_off[i]);
        s[4] = (1 << 4) | 2;   /* global, function */
        s[5] = 0;
        put16(s + 6, SHN_UNDEF);
    }

    /* The hash table. */
    uint32_t *buckets = (uint32_t *)(hashtab + 8);
    uint32_t *chain = buckets + nbucket;
    put32(hashtab, (uint32_t)nbucket);
    put32(hashtab + 4, (uint32_t)(nimports + 1));
    for (int i = 0; i < nimports; i++) {
        uint32_t h = elf_hash(imports[i]) % (uint32_t)nbucket;
        chain[i + 1] = buckets[h];
        buckets[h] = (uint32_t)(i + 1);
    }

    /* The relocations: every slot of the table is a jump slot. */
    for (int i = 0; i < nimports; i++) {
        uint8_t *r = rela + (size_t)i * 24;
        put64(r, addr_got + 24 + (uint64_t)i * 8);
        put64(r + 8, ((uint64_t)(i + 1) << 32) | R_X86_64_JUMP_SLOT);
    }

    /* The dynamic section. */
    Buf dyn;
    memset(&dyn, 0, sizeof(dyn));
    {
        uint64_t v[2];
        for (int i = 0; i < nneeded; i++) {
            v[0] = DT_NEEDED; v[1] = needed_off[i];
            buf_bytes(&dyn, v, 16);
        }
        v[0] = DT_HASH; v[1] = addr_hash;          buf_bytes(&dyn, v, 16);
        v[0] = DT_STRTAB; v[1] = addr_dynstr;       buf_bytes(&dyn, v, 16);
        v[0] = DT_SYMTAB; v[1] = addr_dynsym;       buf_bytes(&dyn, v, 16);
        v[0] = DT_STRSZ; v[1] = strtab.len;         buf_bytes(&dyn, v, 16);
        v[0] = DT_SYMENT; v[1] = 24;                buf_bytes(&dyn, v, 16);
        v[0] = DT_RELA; v[1] = addr_rela;          buf_bytes(&dyn, v, 16);
        v[0] = DT_RELASZ; v[1] = rela_size;         buf_bytes(&dyn, v, 16);
        v[0] = DT_RELAENT; v[1] = 24;               buf_bytes(&dyn, v, 16);
        v[0] = DT_PLTGOT; v[1] = addr_got;          buf_bytes(&dyn, v, 16);
        v[0] = DT_PLTRELSZ; v[1] = rela_size;       buf_bytes(&dyn, v, 16);
        v[0] = DT_PLTREL; v[1] = DT_RELA;            buf_bytes(&dyn, v, 16);
        v[0] = DT_JMPREL; v[1] = addr_rela;          buf_bytes(&dyn, v, 16);
        if (has_runpath) {
            v[0] = DT_RUNPATH; v[1] = runpath_off;  buf_bytes(&dyn, v, 16);
        }
        v[0] = DT_BIND_NOW; v[1] = 0;               buf_bytes(&dyn, v, 16);
        v[0] = DT_FLAGS; v[1] = DF_BIND_NOW;        buf_bytes(&dyn, v, 16);
        v[0] = DT_NULL; v[1] = 0;                   buf_bytes(&dyn, v, 16);
    }
    if (dyn.len / 16 != dyn_entries) {
        snprintf(err, errlen, "the dynamic section has the wrong size");
        goto fail;
    }

    /* The fixups of the assembler are resolved now that every address is
     * known.
     *
     * A 32 bit fixup is a displacement: the distance from the end of the
     * instruction to its target. A 64 bit fixup is an absolute address.
     * A label becomes an address inside the machine code, a piece of data
     * becomes the address of that data, and an import becomes the address
     * of the stub that reaches it. */
    for (int i = 0; i < x64_fixup_count(code); i++) {
        X64Fixup fx;
        if (!x64_fixup(code, i, &fx)) continue;
        uint64_t target;
        if (fx.label >= 0) {
            int off = x64_label_offset(code, fx.label);
            if (off < 0) {
                snprintf(err, errlen, "the machine code refers to an unbound label");
                goto fail;
            }
            target = addr_text + (uint64_t)off + (uint64_t)fx.addend;
        } else if (fx.data >= 0) {
            if (fx.data >= ndata) {
                snprintf(err, errlen, "the machine code names unknown data");
                goto fail;
            }
            uint64_t base = prog->data[fx.data].writable
                                ? addr_data + off_named : addr_rodata;
            target = base + (uint64_t)item_off[fx.data] + (uint64_t)fx.addend;
        } else {
            int imp = (fx.symbol >= 0 && fx.symbol < x64_symbol_count(code))
                          ? sym_import[fx.symbol] : -1;
            if (imp < 0) {
                snprintf(err, errlen, "the machine code refers to an unknown symbol");
                goto fail;
            }
            target = addr_text + text_len + (uint64_t)imp * PLT_STUB +
                     (uint64_t)fx.addend;
        }
        if (fx.width == 64) {
            x64_patch64(code, fx.at, target);
        } else {
            uint64_t here = addr_text + fx.at + 4;
            x64_patch32(code, fx.at, (uint32_t)(int32_t)(int64_t)(target - here));
        }
    }

    /* The file. */
    FILE *f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errlen, "cannot write %s", path);
        goto fail;
    }

    /* The section names. */
    Buf shstr;
    memset(&shstr, 0, sizeof(shstr));
    buf_bytes(&shstr, "", 1);
    uint32_t sh_off[13];
    static const char *shnames[13] = {
        "", ".interp", ".text", ".rodata", ".data", ".dynamic", ".dynsym",
        ".dynstr", ".hash", ".rela.dyn", ".plt", ".got", ".shstrtab"
    };
    for (int i = 0; i < 13; i++) {
        sh_off[i] = (uint32_t)shstr.len;
        buf_bytes(&shstr, shnames[i], strlen(shnames[i]) + 1);
    }

    /* The file header. */
    uint8_t hdr[ELF_HDR_SIZE];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 0x7f; hdr[1] = 'E'; hdr[2] = 'L'; hdr[3] = 'F';
    hdr[4] = ELFCLASS64;
    hdr[5] = ELFDATA2LSB;
    hdr[6] = EV_CURRENT;
    put16(hdr + 16, ET_EXEC);
    put16(hdr + 18, EM_X86_64);
    put32(hdr + 20, EV_CURRENT);
    put64(hdr + 24, addr_text + entry);
    put64(hdr + 32, ELF_HDR_SIZE);
    put64(hdr + 40, 0);            /* the section headers are patched below */
    put32(hdr + 48, 0);
    put16(hdr + 52, ELF_HDR_SIZE);
    put16(hdr + 54, PHDR_SIZE);
    put16(hdr + 56, (uint16_t)nphdr);
    put16(hdr + 58, SHDR_SIZE);
    put16(hdr + 60, 13);
    put16(hdr + 62, 12);
    fwrite(hdr, 1, sizeof(hdr), f);

    /* The program headers. They are filled in one at a time, so that the
     * number of them always agrees with the number that is written. */
    Elf64_Phdr ph[6];
    memset(ph, 0, sizeof(ph));
    int np = 0;

    /* The program header table itself. */
    ph[np].p_type = PT_PHDR;
    ph[np].p_flags = PF_R;
    ph[np].p_offset = ELF_HDR_SIZE;
    ph[np].p_vaddr = BASE + ELF_HDR_SIZE;
    ph[np].p_paddr = BASE + ELF_HDR_SIZE;
    ph[np].p_filesz = (uint64_t)nphdr * PHDR_SIZE;
    ph[np].p_memsz = (uint64_t)nphdr * PHDR_SIZE;
    ph[np].p_align = 8;
    np++;

    /* The interpreter. */
    ph[np].p_type = PT_INTERP;
    ph[np].p_flags = PF_R;
    ph[np].p_offset = ELF_HDR_SIZE + (size_t)nphdr * PHDR_SIZE;
    ph[np].p_vaddr = BASE + ph[np].p_offset;
    ph[np].p_paddr = BASE + ph[np].p_offset;
    ph[np].p_filesz = strlen(INTERP_PATH) + 1;
    ph[np].p_memsz = ph[np].p_filesz;
    ph[np].p_align = 1;
    np++;

    /* The first load segment covers the headers, the interpreter and the
     * machine code. */
    ph[np].p_type = PT_LOAD;
    ph[np].p_flags = PF_R | PF_X;
    ph[np].p_offset = 0;
    ph[np].p_vaddr = BASE;
    ph[np].p_paddr = BASE;
    ph[np].p_filesz = (uint64_t)(text_off + text_total);
    ph[np].p_memsz = ph[np].p_filesz;
    ph[np].p_align = PAGE;
    np++;

    /* The read-only data. */
    if (rodata_len > 0) {
        ph[np].p_type = PT_LOAD;
        ph[np].p_flags = PF_R;
        ph[np].p_offset = rodata_off;
        ph[np].p_vaddr = addr_rodata;
        ph[np].p_paddr = addr_rodata;
        ph[np].p_filesz = (uint64_t)rodata_len;
        ph[np].p_memsz = ph[np].p_filesz;
        ph[np].p_align = PAGE;
        np++;
    }

    /* The writable data. */
    ph[np].p_type = PT_LOAD;
    ph[np].p_flags = PF_R | PF_W;
    ph[np].p_offset = data_off;
    ph[np].p_vaddr = addr_data;
    ph[np].p_paddr = addr_data;
    ph[np].p_filesz = (uint64_t)data_total;
    ph[np].p_memsz = (uint64_t)(data_total + bss_size);
    ph[np].p_align = PAGE;
    np++;

    /* The dynamic section. */
    ph[np].p_type = PT_DYNAMIC;
    ph[np].p_flags = PF_R | PF_W;
    ph[np].p_offset = data_off + off_dynamic;
    ph[np].p_vaddr = addr_dynamic;
    ph[np].p_paddr = addr_dynamic;
    ph[np].p_filesz = dyn.len;
    ph[np].p_memsz = dyn.len;
    ph[np].p_align = 8;
    np++;

    for (int i = 0; i < np; i++) {
        uint8_t b[PHDR_SIZE];
        memset(b, 0, sizeof(b));
        put32(b, ph[i].p_type);
        put32(b + 4, ph[i].p_flags);
        put64(b + 8, ph[i].p_offset);
        put64(b + 16, ph[i].p_vaddr);
        put64(b + 24, ph[i].p_paddr);
        put64(b + 32, ph[i].p_filesz);
        put64(b + 40, ph[i].p_memsz);
        put64(b + 48, ph[i].p_align);
        fwrite(b, 1, PHDR_SIZE, f);
    }
    fwrite(INTERP_PATH, 1, strlen(INTERP_PATH) + 1, f);

    /* The text: the machine code, then the stubs. The code was patched
     * above, so it is read again. */
    fseek(f, (long)text_off, SEEK_SET);
    fwrite(x64_data(code, &text_len), 1, text_len, f);
    fwrite(plt, 1, plt_size, f);

    /* The read-only data. */
    if (rodata_len) {
        fseek(f, (long)rodata_off, SEEK_SET);
        size_t at = 0;
        for (int i = 0; i < ndata; i++) {
            if (prog->data[i].writable) continue;
            /* The room the alignment asks for is left empty. */
            while (at < item_off[i]) {
                static const uint8_t zero[16] = {0};
                size_t pad = item_off[i] - at;
                size_t chunk = pad < sizeof(zero) ? pad : sizeof(zero);
                fwrite(zero, 1, chunk, f);
                at += chunk;
            }
            fwrite(prog->data[i].bytes, 1, prog->data[i].len, f);
            at += prog->data[i].len;
        }
    }

    /* The writable data. */
    fseek(f, (long)data_off, SEEK_SET);
    if (data_len) fwrite(data, 1, data_len, f);
    if (wdata_len) {
        fseek(f, (long)(data_off + off_named), SEEK_SET);
        size_t at = 0;
        for (int i = 0; i < ndata; i++) {
            if (!prog->data[i].writable) continue;
            while (at < item_off[i]) {
                static const uint8_t zero[16] = {0};
                size_t pad = item_off[i] - at;
                size_t chunk = pad < sizeof(zero) ? pad : sizeof(zero);
                fwrite(zero, 1, chunk, f);
                at += chunk;
            }
            fwrite(prog->data[i].bytes, 1, prog->data[i].len, f);
            at += prog->data[i].len;
        }
    }
    fseek(f, (long)(data_off + off_dynstr), SEEK_SET);
    fwrite(strtab.p, 1, strtab.len, f);
    fseek(f, (long)(data_off + off_dynsym), SEEK_SET);
    fwrite(symtab, 1, sym_size, f);
    fseek(f, (long)(data_off + off_hash), SEEK_SET);
    fwrite(hashtab, 1, hash_size, f);
    fseek(f, (long)(data_off + off_rela), SEEK_SET);
    fwrite(rela, 1, rela_size, f);
    fseek(f, (long)(data_off + off_got), SEEK_SET);
    fwrite(got, 1, got_size, f);
    fseek(f, (long)(data_off + off_dynamic), SEEK_SET);
    fwrite(dyn.p, 1, dyn.len, f);

    /* The section headers. */
    size_t shdr_off = align_up(data_off + off_dynamic + dyn.len, 8);
    Elf64_Shdr sh[13];
    memset(sh, 0, sizeof(sh));

    sh[1].sh_name = sh_off[1];
    sh[1].sh_type = SHT_PROGBITS;
    sh[1].sh_flags = SHF_ALLOC;
    sh[1].sh_addr = BASE + ph[1].p_offset;
    sh[1].sh_offset = ph[1].p_offset;
    sh[1].sh_size = ph[1].p_filesz;
    sh[1].sh_addralign = 1;

    sh[2].sh_name = sh_off[2];
    sh[2].sh_type = SHT_PROGBITS;
    sh[2].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
    sh[2].sh_addr = addr_text;
    sh[2].sh_offset = text_off;
    sh[2].sh_size = text_total;
    sh[2].sh_addralign = 16;

    sh[3].sh_name = sh_off[3];
    sh[3].sh_type = SHT_PROGBITS;
    sh[3].sh_flags = SHF_ALLOC;
    sh[3].sh_addr = addr_rodata;
    sh[3].sh_offset = rodata_off;
    sh[3].sh_size = rodata_len;
    sh[3].sh_addralign = 8;

    sh[4].sh_name = sh_off[4];
    sh[4].sh_type = SHT_PROGBITS;
    sh[4].sh_flags = SHF_ALLOC | SHF_WRITE;
    sh[4].sh_addr = addr_data;
    sh[4].sh_offset = data_off;
    sh[4].sh_size = data_total;
    sh[4].sh_addralign = 8;

    sh[5].sh_name = sh_off[5];
    sh[5].sh_type = SHT_DYNAMIC;
    sh[5].sh_flags = SHF_ALLOC | SHF_WRITE;
    sh[5].sh_addr = addr_dynamic;
    sh[5].sh_offset = data_off + off_dynamic;
    sh[5].sh_size = dyn.len;
    sh[5].sh_link = 7;   /* the string table */
    sh[5].sh_addralign = 8;

    sh[6].sh_name = sh_off[6];
    sh[6].sh_type = SHT_DYNSYM;
    sh[6].sh_flags = SHF_ALLOC;
    sh[6].sh_addr = addr_dynsym;
    sh[6].sh_offset = data_off + off_dynsym;
    sh[6].sh_size = sym_size;
    sh[6].sh_link = 7;   /* the string table */
    sh[6].sh_info = 1;   /* the first symbol that is not local */
    sh[6].sh_addralign = 8;
    sh[6].sh_entsize = 24;

    sh[7].sh_name = sh_off[7];
    sh[7].sh_type = SHT_STRTAB;
    sh[7].sh_flags = SHF_ALLOC;
    sh[7].sh_addr = addr_dynstr;
    sh[7].sh_offset = data_off + off_dynstr;
    sh[7].sh_size = strtab.len;
    sh[7].sh_addralign = 1;

    sh[8].sh_name = sh_off[8];
    sh[8].sh_type = SHT_HASH;
    sh[8].sh_flags = SHF_ALLOC;
    sh[8].sh_addr = addr_hash;
    sh[8].sh_offset = data_off + off_hash;
    sh[8].sh_size = hash_size;
    sh[8].sh_link = 6;   /* the symbol table */
    sh[8].sh_addralign = 8;
    sh[8].sh_entsize = 4;

    sh[9].sh_name = sh_off[9];
    sh[9].sh_type = SHT_RELA;
    sh[9].sh_flags = SHF_ALLOC;
    sh[9].sh_addr = addr_rela;
    sh[9].sh_offset = data_off + off_rela;
    sh[9].sh_size = rela_size;
    sh[9].sh_link = 6;   /* the symbol table */
    sh[9].sh_addralign = 8;
    sh[9].sh_entsize = 24;

    sh[10].sh_name = sh_off[10];
    sh[10].sh_type = SHT_PROGBITS;
    sh[10].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
    sh[10].sh_addr = addr_text + text_len;
    sh[10].sh_offset = text_off + text_len;
    sh[10].sh_size = plt_size;
    sh[10].sh_addralign = 16;

    sh[11].sh_name = sh_off[11];
    sh[11].sh_type = SHT_PROGBITS;
    sh[11].sh_flags = SHF_ALLOC | SHF_WRITE;
    sh[11].sh_addr = addr_got;
    sh[11].sh_offset = data_off + off_got;
    sh[11].sh_size = got_size;
    sh[11].sh_addralign = 8;

    sh[12].sh_name = sh_off[12];
    sh[12].sh_type = SHT_STRTAB;
    sh[12].sh_offset = shdr_off + 13 * SHDR_SIZE;
    sh[12].sh_size = shstr.len;
    sh[12].sh_addralign = 1;

    fseek(f, (long)shdr_off, SEEK_SET);
    for (int i = 0; i < 13; i++) {
        uint8_t b[SHDR_SIZE];
        memset(b, 0, sizeof(b));
        put32(b, sh[i].sh_name);
        put32(b + 4, sh[i].sh_type);
        put64(b + 8, sh[i].sh_flags);
        put64(b + 16, sh[i].sh_addr);
        put64(b + 24, sh[i].sh_offset);
        put64(b + 32, sh[i].sh_size);
        put32(b + 40, sh[i].sh_link);
        put32(b + 44, sh[i].sh_info);
        put64(b + 48, sh[i].sh_addralign);
        put64(b + 56, sh[i].sh_entsize);
        fwrite(b, 1, SHDR_SIZE, f);
    }
    fwrite(shstr.p, 1, shstr.len, f);

    /* Patch the section header offset into the file header. */
    fseek(f, 40, SEEK_SET);
    put64(hdr + 40, shdr_off);
    fwrite(hdr + 40, 1, 8, f);

    fclose(f);
    chmod(path, 0755);

    free(plt); free(got); free(symtab); free(hashtab); free(rela);
    free(dyn.p); free(shstr.p); free(strtab.p);
    free(import_off); free(needed_off); free(item_off); free(sym_import);
    for (int i = 0; i < nimports; i++) free(imports[i]);
    free(imports);
    return true;

fail:
    free(plt); free(got); free(symtab); free(hashtab); free(rela);
    free(dyn.p); free(strtab.p);
    free(import_off); free(needed_off); free(item_off); free(sym_import);
    for (int i = 0; i < nimports; i++) free(imports[i]);
    free(imports);
    return false;
}
