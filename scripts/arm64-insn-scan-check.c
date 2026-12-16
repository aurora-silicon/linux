// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host ELF64 AArch64 scanner for classified system instructions.
 *
 * Links directly against arch/arm64/lib/insn_scan.c so the kernel,
 * host tool, and freestanding monitor/hypervisor code share the same
 * instruction-rule tables.
 */

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "apple_insn_rules.h"
#include "insn_scan.h"

struct sym_entry {
	uint32_t shndx;
	uint64_t addr;
	const char *name;
	uint8_t type;
};

struct map_entry {
	uint32_t shndx;
	uint64_t addr;
	bool is_data;
};

struct sym_table {
	struct sym_entry *syms;
	size_t nsyms;
	struct map_entry *maps;
	size_t nmaps;
};

struct hit_record {
	char *file;
	char *section;
	char *sym_name;
	uint64_t sym_off;
	uint64_t addr;
	uint32_t insn;
	uint32_t rule_flags;
	const char *rule_name;
	const char *kind;
};

struct hit_list {
	struct hit_record *items;
	size_t count;
	size_t cap;
};

struct reg_group {
	const char *rule_name;
	uint32_t rule_flags;
	size_t start;
	size_t count;
	size_t code_cnt;
	size_t data_cnt;
	size_t unknown_cnt;
};

struct scan_stats {
	size_t files;
	size_t sections;
	uint64_t bytes;
	size_t total_hits;
	size_t forbid_hits;
	size_t report_hits;
	size_t code_hits;
	size_t data_hits;
	size_t unknown_hits;
};

static int cmp_sym(const void *a, const void *b)
{
	const struct sym_entry *sa = a;
	const struct sym_entry *sb = b;

	if (sa->shndx != sb->shndx)
		return sa->shndx < sb->shndx ? -1 : 1;
	if (sa->addr != sb->addr)
		return sa->addr < sb->addr ? -1 : 1;
	if (sa->type == STT_FUNC && sb->type != STT_FUNC)
		return -1;
	if (sa->type != STT_FUNC && sb->type == STT_FUNC)
		return 1;
	return 0;
}

static int cmp_map(const void *a, const void *b)
{
	const struct map_entry *ma = a;
	const struct map_entry *mb = b;

	if (ma->shndx != mb->shndx)
		return ma->shndx < mb->shndx ? -1 : 1;
	if (ma->addr != mb->addr)
		return ma->addr < mb->addr ? -1 : 1;
	return 0;
}

static int class_rank(uint32_t flags)
{
	if (flags & ARM64_INSN_RULE_FORBID)
		return 0;
	if (flags & ARM64_INSN_RULE_REPORT)
		return 1;
	return 2;
}

static int cmp_hit(const void *a, const void *b)
{
	const struct hit_record *ha = a;
	const struct hit_record *hb = b;
	int ra = class_rank(ha->rule_flags);
	int rb = class_rank(hb->rule_flags);
	int c;

	if (ra != rb)
		return ra < rb ? -1 : 1;
	c = strcmp(ha->rule_name, hb->rule_name);
	if (c)
		return c;
	c = strcmp(ha->file, hb->file);
	if (c)
		return c;
	c = strcmp(ha->section, hb->section);
	if (c)
		return c;
	if (ha->addr != hb->addr)
		return ha->addr < hb->addr ? -1 : 1;
	return 0;
}

static int cmp_group(const void *a, const void *b)
{
	const struct reg_group *ga = a;
	const struct reg_group *gb = b;
	int ra = class_rank(ga->rule_flags);
	int rb = class_rank(gb->rule_flags);

	if (ra != rb)
		return ra < rb ? -1 : 1;
	if (ga->count != gb->count)
		return ga->count > gb->count ? -1 : 1;
	return strcmp(ga->rule_name, gb->rule_name);
}

static bool is_mapping_sym(const char *name, bool *is_data)
{
	if (!name || name[0] != '$')
		return false;
	if ((name[1] == 'd' || name[1] == 'x') &&
	    (name[2] == '\0' || name[2] == '.')) {
		*is_data = (name[1] == 'd');
		return true;
	}
	return false;
}

static void free_sym_table(struct sym_table *st)
{
	free(st->syms);
	free(st->maps);
	memset(st, 0, sizeof(*st));
}

static void free_hit_list(struct hit_list *hl)
{
	size_t i;

	for (i = 0; i < hl->count; i++) {
		free(hl->items[i].file);
		free(hl->items[i].section);
		free(hl->items[i].sym_name);
	}
	free(hl->items);
	memset(hl, 0, sizeof(*hl));
}

static int append_hit(struct hit_list *hl, const char *file,
		      const char *section, const char *sym_name,
		      uint64_t sym_off, uint64_t addr, uint32_t insn,
		      const struct arm64_insn_rule *rule, const char *kind)
{
	struct hit_record *rec;

	if (hl->count == hl->cap) {
		size_t ncap = hl->cap ? hl->cap * 2 : 64;
		struct hit_record *nitems = realloc(hl->items,
						    ncap * sizeof(*nitems));

		if (!nitems)
			return -1;
		hl->items = nitems;
		hl->cap = ncap;
	}

	rec = &hl->items[hl->count];
	rec->file = strdup(file);
	rec->section = strdup(section);
	rec->sym_name = strdup(sym_name ? sym_name : "<nosym>");
	if (!rec->file || !rec->section || !rec->sym_name) {
		free(rec->file);
		free(rec->section);
		free(rec->sym_name);
		return -1;
	}
	rec->sym_off = sym_off;
	rec->addr = addr;
	rec->insn = insn;
	rec->rule_flags = rule->flags;
	rec->rule_name = rule->name;
	rec->kind = kind;
	hl->count++;
	return 0;
}

static bool range_ok(size_t file_size, uint64_t off, uint64_t len)
{
	return off <= file_size && len <= file_size - off;
}

static int load_sym_table(const uint8_t *base, size_t file_size,
			  const Elf64_Shdr *shdrs, uint32_t shnum,
			  struct sym_table *out)
{
	const Elf64_Shdr *sym_sh = NULL;
	const Elf64_Shdr *str_sh = NULL;
	const uint32_t *shndx_tab = NULL;
	size_t shndx_cnt = 0;
	const Elf64_Sym *raw;
	const char *strtab;
	size_t count, i;

	memset(out, 0, sizeof(*out));

	for (i = 0; i < shnum; i++) {
		if (shdrs[i].sh_type == SHT_SYMTAB) {
			sym_sh = &shdrs[i];
			break;
		}
	}
	if (!sym_sh) {
		for (i = 0; i < shnum; i++) {
			if (shdrs[i].sh_type == SHT_DYNSYM) {
				sym_sh = &shdrs[i];
				break;
			}
		}
	}
	if (!sym_sh || sym_sh->sh_entsize < sizeof(Elf64_Sym))
		return 0;
	if (sym_sh->sh_link >= shnum)
		return 0;
	str_sh = &shdrs[sym_sh->sh_link];
	if (!range_ok(file_size, sym_sh->sh_offset, sym_sh->sh_size) ||
	    !range_ok(file_size, str_sh->sh_offset, str_sh->sh_size))
		return -1;

	for (i = 0; i < shnum; i++) {
		if (shdrs[i].sh_type == SHT_SYMTAB_SHNDX &&
		    shdrs[i].sh_link == (uint32_t)(sym_sh - shdrs) &&
		    range_ok(file_size, shdrs[i].sh_offset, shdrs[i].sh_size)) {
			shndx_tab = (const uint32_t *)(base + shdrs[i].sh_offset);
			shndx_cnt = shdrs[i].sh_size / sizeof(uint32_t);
			break;
		}
	}

	raw = (const Elf64_Sym *)(base + sym_sh->sh_offset);
	strtab = (const char *)(base + str_sh->sh_offset);
	count = sym_sh->sh_size / sym_sh->sh_entsize;

	out->syms = calloc(count ? count : 1, sizeof(*out->syms));
	out->maps = calloc(count ? count : 1, sizeof(*out->maps));
	if (!out->syms || !out->maps) {
		free_sym_table(out);
		return -1;
	}

	for (i = 0; i < count; i++) {
		const Elf64_Sym *s = (const Elf64_Sym *)((const uint8_t *)raw +
							 i * sym_sh->sh_entsize);
		uint32_t shndx = s->st_shndx;
		uint8_t type = ELF64_ST_TYPE(s->st_info);
		const char *name;
		bool is_data = false;

		if (shndx == SHN_XINDEX) {
			if (!shndx_tab || i >= shndx_cnt)
				continue;
			shndx = shndx_tab[i];
		} else if (shndx == SHN_UNDEF || shndx >= SHN_LORESERVE) {
			continue;
		}

		if (s->st_name >= str_sh->sh_size)
			continue;
		name = strtab + s->st_name;

		if (is_mapping_sym(name, &is_data)) {
			out->maps[out->nmaps].shndx = shndx;
			out->maps[out->nmaps].addr = s->st_value;
			out->maps[out->nmaps].is_data = is_data;
			out->nmaps++;
			continue;
		}

		if (type == STT_FILE || type == STT_SECTION || name[0] == '\0')
			continue;
		out->syms[out->nsyms].shndx = shndx;
		out->syms[out->nsyms].addr = s->st_value;
		out->syms[out->nsyms].name = name;
		out->syms[out->nsyms].type = type;
		out->nsyms++;
	}

	qsort(out->syms, out->nsyms, sizeof(*out->syms), cmp_sym);
	qsort(out->maps, out->nmaps, sizeof(*out->maps), cmp_map);
	return 0;
}

static const struct sym_entry *find_sym(const struct sym_table *st,
					uint32_t shndx, uint64_t addr)
{
	size_t lo = 0, hi = st->nsyms;
	const struct sym_entry *best = NULL;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const struct sym_entry *e = &st->syms[mid];

		if (e->shndx < shndx || (e->shndx == shndx && e->addr <= addr)) {
			if (e->shndx == shndx)
				best = e;
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	if (best) {
		size_t idx = (size_t)(best - st->syms);

		while (idx > 0 &&
		       st->syms[idx - 1].shndx == best->shndx &&
		       st->syms[idx - 1].addr == best->addr) {
			idx--;
			best = &st->syms[idx];
		}
	}
	return best;
}

static const char *classify_mapping(const struct sym_table *st,
				    uint32_t shndx, uint64_t addr,
				    struct scan_stats *stats)
{
	size_t lo = 0, hi = st->nmaps;
	const struct map_entry *best = NULL;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const struct map_entry *m = &st->maps[mid];

		if (m->shndx < shndx || (m->shndx == shndx && m->addr <= addr)) {
			if (m->shndx == shndx)
				best = m;
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	if (!best) {
		stats->unknown_hits++;
		return "unknown";
	}
	if (best->is_data) {
		stats->data_hits++;
		return "data:$d";
	}
	stats->code_hits++;
	return "code";
}

static void format_reg(uint32_t rt, char buf[8])
{
	if (rt == 31)
		snprintf(buf, 8, "xzr");
	else
		snprintf(buf, 8, "x%u", rt);
}

static int scan_elf_file(const char *path,
			 const struct arm64_insn_table *const *tables,
			 size_t nr_tables, uint32_t flag_mask,
			 struct hit_list *hits, struct scan_stats *stats)
{
	struct stat sb;
	uint8_t *base;
	const Elf64_Ehdr *ehdr;
	const Elf64_Shdr *shdrs;
	const char *shstrtab = NULL;
	size_t shstr_size = 0;
	uint32_t shnum, shstrndx, i;
	struct sym_table symtab;
	int fd, ret = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "error: cannot open %s: %s\n",
			path, strerror(errno));
		return -1;
	}
	if (fstat(fd, &sb) < 0) {
		fprintf(stderr, "error: cannot stat %s: %s\n",
			path, strerror(errno));
		close(fd);
		return -1;
	}
	if ((size_t)sb.st_size < sizeof(Elf64_Ehdr)) {
		fprintf(stderr, "error: %s is too small to be ELF64\n", path);
		close(fd);
		return -1;
	}

	base = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (base == MAP_FAILED) {
		fprintf(stderr, "error: cannot mmap %s: %s\n",
			path, strerror(errno));
		return -1;
	}

	ehdr = (const Elf64_Ehdr *)base;
	if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
	    ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
	    ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
	    ehdr->e_machine != EM_AARCH64) {
		fprintf(stderr, "error: %s is not a little-endian AArch64 ELF64 file\n",
			path);
		ret = -1;
		goto out_unmap;
	}

	if (ehdr->e_shoff == 0 || ehdr->e_shentsize != sizeof(Elf64_Shdr)) {
		fprintf(stderr, "error: %s has no valid section table\n", path);
		ret = -1;
		goto out_unmap;
	}

	if (!range_ok((size_t)sb.st_size, ehdr->e_shoff, sizeof(Elf64_Shdr))) {
		fprintf(stderr, "error: %s section header table out of bounds\n", path);
		ret = -1;
		goto out_unmap;
	}

	shdrs = (const Elf64_Shdr *)(base + ehdr->e_shoff);
	shnum = ehdr->e_shnum == 0 ? (uint32_t)shdrs[0].sh_size : ehdr->e_shnum;
	shstrndx = ehdr->e_shstrndx == SHN_XINDEX ?
		   shdrs[0].sh_link : ehdr->e_shstrndx;

	if (!range_ok((size_t)sb.st_size, ehdr->e_shoff,
		      (uint64_t)shnum * sizeof(Elf64_Shdr))) {
		fprintf(stderr, "error: %s section table truncated\n", path);
		ret = -1;
		goto out_unmap;
	}

	if (shstrndx < shnum &&
	    range_ok((size_t)sb.st_size, shdrs[shstrndx].sh_offset,
		     shdrs[shstrndx].sh_size)) {
		shstrtab = (const char *)(base + shdrs[shstrndx].sh_offset);
		shstr_size = shdrs[shstrndx].sh_size;
	}

	if (load_sym_table(base, (size_t)sb.st_size, shdrs, shnum, &symtab) < 0) {
		fprintf(stderr, "error: failed to parse symbol table in %s\n", path);
		ret = -1;
		goto out_unmap;
	}

	stats->files++;

	for (i = 0; i < shnum; i++) {
		const Elf64_Shdr *sh = &shdrs[i];
		const char *sec_name = "<unnamed>";
		const uint8_t *sec_data;
		size_t pos = 0;

		if (!(sh->sh_flags & SHF_EXECINSTR) ||
		    sh->sh_type == SHT_NOBITS || sh->sh_size == 0)
			continue;

		if (!range_ok((size_t)sb.st_size, sh->sh_offset, sh->sh_size)) {
			fprintf(stderr, "error: %s section %u truncated\n", path, i);
			ret = -1;
			break;
		}

		if (shstrtab && sh->sh_name < shstr_size)
			sec_name = shstrtab + sh->sh_name;

		sec_data = base + sh->sh_offset;
		stats->sections++;
		stats->bytes += sh->sh_size;

		while (pos + 4 <= sh->sh_size) {
			struct arm64_insn_scan_hit hit;
			uint64_t hit_off, hit_addr, sym_off;
			const struct sym_entry *sym;
			const char *kind;

			if (!arm64_insn_scan_tables(sec_data + pos,
						    sh->sh_size - pos,
						    tables, nr_tables,
						    flag_mask, &hit))
				break;

			hit_off = pos + hit.offset;
			hit_addr = sh->sh_addr + hit_off;
			sym = find_sym(&symtab, i, hit_addr);
			sym_off = sym ? hit_addr - sym->addr : hit_off;
			kind = classify_mapping(&symtab, i, hit_addr, stats);
			stats->total_hits++;
			if (hit.rule->flags & ARM64_INSN_RULE_FORBID)
				stats->forbid_hits++;
			else if (hit.rule->flags & ARM64_INSN_RULE_REPORT)
				stats->report_hits++;

			if (append_hit(hits, path, sec_name,
				       sym ? sym->name : NULL, sym_off,
				       hit_addr, hit.insn, hit.rule, kind) < 0) {
				fprintf(stderr, "error: out of memory recording hit\n");
				ret = -1;
				break;
			}

			pos = hit_off + 4;
		}
		if (ret < 0)
			break;
	}

	free_sym_table(&symtab);
out_unmap:
	munmap(base, (size_t)sb.st_size);
	return ret;
}

static const char *class_label(uint32_t flags)
{
	if (flags & ARM64_INSN_RULE_FORBID)
		return "forbid";
	if (flags & ARM64_INSN_RULE_REPORT)
		return "report";
	return "other";
}

static int print_grouped_report(struct hit_list *hl)
{
	struct reg_group *groups;
	size_t ngroups = 0, i, j;
	int cur_rank = -1;

	if (!hl->count)
		return 0;

	qsort(hl->items, hl->count, sizeof(*hl->items), cmp_hit);

	groups = calloc(hl->count, sizeof(*groups));
	if (!groups)
		return -1;

	for (i = 0; i < hl->count; ) {
		struct reg_group *g = &groups[ngroups++];

		g->rule_name = hl->items[i].rule_name;
		g->rule_flags = hl->items[i].rule_flags;
		g->start = i;
		while (i < hl->count &&
		       class_rank(hl->items[i].rule_flags) == class_rank(g->rule_flags) &&
		       strcmp(hl->items[i].rule_name, g->rule_name) == 0) {
			if (strcmp(hl->items[i].kind, "code") == 0)
				g->code_cnt++;
			else if (strcmp(hl->items[i].kind, "data:$d") == 0)
				g->data_cnt++;
			else
				g->unknown_cnt++;
			g->count++;
			i++;
		}
	}

	qsort(groups, ngroups, sizeof(*groups), cmp_group);

	for (i = 0; i < ngroups; i++) {
		const struct reg_group *g = &groups[i];
		int r = class_rank(g->rule_flags);

		if (r != cur_rank) {
			size_t class_total = 0;

			for (j = i; j < ngroups && class_rank(groups[j].rule_flags) == r; j++)
				class_total += groups[j].count;
			printf("=== class: %s (%zu hit%s) ===\n",
			       class_label(g->rule_flags), class_total,
			       class_total == 1 ? "" : "s");
			cur_rank = r;
		}

		printf("  %s: %zu hit%s (code=%zu data=%zu unknown=%zu)\n",
		       g->rule_name, g->count, g->count == 1 ? "" : "s",
		       g->code_cnt, g->data_cnt, g->unknown_cnt);

		for (j = 0; j < g->count; j++) {
			const struct hit_record *h = &hl->items[g->start + j];
			char reg[8];

			format_reg(h->insn & 0x1fU, reg);
			printf("    %s: %s %s+0x%" PRIx64 " (0x%" PRIx64
			       " 0x%08x Rt=%s [%s])\n",
			       h->file, h->section, h->sym_name, h->sym_off,
			       h->addr, h->insn, reg, h->kind);
		}
	}

	free(groups);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [--apple] [--class forbid|report|all] [--no-fail] <vmlinux|module.ko> [...]\n"
		"Scan executable sections of AArch64 ELF files against classified instruction tables.\n"
		"  --apple    Use the Apple GL2/SPRR policy table (forbid vs hardware-blocked report)\n"
		"  --class C  Select rule class to scan (default: all)\n"
		"  --no-fail  Exit 0 even when matches are found\n",
		prog);
}

int main(int argc, char **argv)
{
	const struct arm64_insn_table *tables[4];
	size_t nr_tables = 0;
	uint32_t flag_mask = ARM64_INSN_RULE_ANY;
	struct hit_list hits;
	struct scan_stats stats;
	bool no_fail = false;
	int i, first_file = 1;
	int errors = 0;

	memset(&hits, 0, sizeof(hits));
	memset(&stats, 0, sizeof(stats));
	tables[nr_tables++] = &arm64_vhe_sysreg_forbidden_table;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--apple") == 0) {
			tables[0] = &apple_gl2_policy_table;
			first_file++;
			continue;
		}
		if (strcmp(argv[i], "--no-fail") == 0) {
			no_fail = true;
			first_file++;
			continue;
		}
		if (strcmp(argv[i], "--class") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "error: --class requires an argument\n");
				usage(argv[0]);
				return 2;
			}
			i++;
			first_file += 2;
			if (strcmp(argv[i], "forbid") == 0) {
				flag_mask = ARM64_INSN_RULE_FORBID;
			} else if (strcmp(argv[i], "report") == 0) {
				flag_mask = ARM64_INSN_RULE_REPORT;
			} else if (strcmp(argv[i], "all") == 0) {
				flag_mask = ARM64_INSN_RULE_ANY;
			} else {
				fprintf(stderr, "error: unknown class %s\n", argv[i]);
				return 2;
			}
			continue;
		}
		if (strcmp(argv[i], "-h") == 0 ||
		    strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		}
		if (strcmp(argv[i], "--") == 0) {
			first_file++;
			break;
		}
		if (argv[i][0] == '-') {
			fprintf(stderr, "error: unknown option %s\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
		break;
	}

	if (first_file >= argc) {
		usage(argv[0]);
		return 2;
	}

	for (i = first_file; i < argc; i++) {
		if (scan_elf_file(argv[i], tables, nr_tables, flag_mask,
				  &hits, &stats) < 0)
			errors++;
	}

	if (print_grouped_report(&hits) < 0) {
		fprintf(stderr, "error: out of memory formatting report\n");
		errors++;
	}

	fprintf(stderr,
		"summary: files=%zu exec_sections=%zu exec_bytes=%" PRIu64
		" hits=%zu (forbid=%zu report=%zu) (code=%zu data=%zu unknown=%zu) errors=%d\n",
		stats.files, stats.sections, stats.bytes, stats.total_hits,
		stats.forbid_hits, stats.report_hits,
		stats.code_hits, stats.data_hits, stats.unknown_hits, errors);

	free_hit_list(&hits);

	if (errors)
		return 2;
	if (!no_fail &&
	    ((flag_mask & ARM64_INSN_RULE_FORBID) ? stats.forbid_hits : stats.total_hits))
		return 1;
	return 0;
}
