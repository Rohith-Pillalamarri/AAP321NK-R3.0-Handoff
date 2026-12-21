/* idu_guard — self-protecting wrapper around the AAP321NK RAM hand-off.
 *
 * The shipped idu_tool stages the arm64 Image at PA 0x44000000 by writing through
 * /dev/mem, clobbering ~14 MB of live RAM on purpose.  After the stock hook runs
 * `drop_caches`, the allocator hands freshly-freed page-cache pages to the next
 * allocations, so idu_tool's own text pages can end up inside 0x44000000+ and get
 * overwritten while it is still staging (observed on this unit: stage died with
 * SIGSEGV/SIGILL before it could fire the SMC, and the clobbered page cache then
 * made the kit binaries unreadable until reboot).
 *
 * This wrapper makes the staging safe:
 *   1. drop_caches, read MemFree, then mmap+touch a "guard" mapping that consumes
 *      almost all free pages and fills each page with a unique (magic, index) tag.
 *   2. read /dev/mem over the three staging ranges (read-only) and record which
 *      guard pages (by index) now sit in the destination ranges.  Allocate a
 *      "canary" mapping to soak up the remaining free pages and scan again: every
 *      destination page is now either guard-owned, canary-owned, or an in-use page
 *      of another process that cannot be reclaimed.
 *   3. release guard pages that are NOT in the destination ranges (identified by
 *      index) to form a safe pool for the child (fresh exec copy, buffers, page
 *      cache), so none of the child's memory can land in the staging ranges.
 *   4. fork+exec a fresh copy of this binary from /tmp.  The child streams
 *      Image/DTB/descriptor to /dev/mem, verifies every byte, and calls
 *      init_module() on pty_owrt2.ko.  On success the TZ SMC never returns and
 *      mainline OpenWrt boots.  The parent blocks in waitpid holding guard+canary.
 *
 * Progress and any SMC return value are written to stdout/stderr (handoff.sh
 * appends that to /configs/handoff.log).
 *
 * The official kit files (owrt_Image, owrt_mem.dtb, desc_blob.bin, pty_owrt2.ko,
 * idu_tool) are used unmodified.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#ifndef SYS_init_module
#define SYS_init_module 105
#endif

#define M1 0x4947554152443131ULL	/* "IGUARD11" */
#define M2 0x4441554c414e4f47ULL
#define C1 0x43414e4152593232ULL	/* "CANARY22" */
#define C2 0x5041545445524e33ULL

#define DEFAULT_KIT "/opt/iduhandoff"
/* Watermarks are computed from /proc/sys/vm/min_free_kbytes.  During the guard
 * phase the stock system is frozen and quiet, so we temporarily lower
 * min_free_kbytes to 6 MB (min 6 MB / low 7.5 MB / high 9 MB) and let
 * guard+canary claim almost all free pages, leaving 10-12 MB above the high
 * watermark.  The original value is restored if the hand-off fails. */
#define TUNE_MIN_FREE_KB 6144L
#define GUARD_RESERVE_KB 12288L		/* free RAM left after guard mapping */
#define FINAL_RESERVE_KB 10240L		/* free RAM left after canary mapping */
#define RELEASE_MB 16			/* safe pool released to child */
#define CHUNK (256 * 1024)

struct pat { uint64_t m1, m2, idx, nonce; };

static uint64_t g_nonce;

static uint64_t make_nonce(void)
{
	uint64_t v = 0;
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		if (read(fd, &v, sizeof v) != (ssize_t)sizeof v) v = 0;
		close(fd);
	}
	if (!v) v = ((uint64_t)time(NULL) << 32) ^ ((uint64_t)getpid() << 16) ^ (uint64_t)clock();
	if (!v) v = 0x9e3779b97f4a7c15ULL;
	return v;
}

struct range {
	const char *name;
	const char *file;
	unsigned long long pa;
	size_t size;
	size_t pages;
};

static struct range ranges[3] = {
	{ "Image", "owrt_Image",    0x44000000ULL, 0, 0 },
	{ "DTB",   "owrt_mem.dtb",  0x48c00000ULL, 0, 0 },
	{ "desc",  "desc_blob.bin", 0x48d00000ULL, 0, 0 },
};
#define NRANGES (sizeof ranges / sizeof ranges[0])

static const char *g_kit = DEFAULT_KIT;
static long long g_t0;
/* Virtual ranges of the guard/canary mappings, excluded from the parent's own
 * pagemap scan (they are supposed to cover target pages). */
static uintptr_t g_excl[2][2];
static long g_orig_min_free = -1;
static int g_frozen;

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static long long rel_ms(void)
{
	return now_ms() - g_t0;
}

static long memfree_kb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[256];
	long v = -1;
	if (!f) return -1;
	while (fgets(line, sizeof line, f)) {
		if (!strncmp(line, "MemFree:", 8)) { sscanf(line + 8, "%ld", &v); break; }
	}
	fclose(f);
	return v;
}

static int drop_caches(void)
{
	int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (fd < 0) return -1;
	ssize_t n = write(fd, "3\n", 2);
	close(fd);
	return n == 2 ? 0 : -1;
}

static long read_long_file(const char *path)
{
	int fd = open(path, O_RDONLY);
	char buf[64];
	ssize_t n;
	if (fd < 0) return -1;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0) return -1;
	buf[n] = 0;
	return strtol(buf, NULL, 10);
}

static int write_long_file(const char *path, long v)
{
	int fd = open(path, O_WRONLY);
	char buf[32];
	int len;
	ssize_t n;
	if (fd < 0) return -1;
	len = snprintf(buf, sizeof buf, "%ld\n", v);
	n = write(fd, buf, (size_t)len);
	close(fd);
	return n == len ? 0 : -1;
}

static void tune_min_free(void)
{
	long cur = read_long_file("/proc/sys/vm/min_free_kbytes");
	if (cur > 0) g_orig_min_free = cur;
	if (cur > TUNE_MIN_FREE_KB) {
		if (write_long_file("/proc/sys/vm/min_free_kbytes", TUNE_MIN_FREE_KB) == 0)
			printf("[guard] min_free_kbytes %ld -> %ld during guard phase\n",
			       cur, TUNE_MIN_FREE_KB);
		else
			printf("[guard] warning: lowering min_free_kbytes failed: %s\n", strerror(errno));
	}
}

/* Stop all other user processes for the duration of the staging.  The stock
 * vendor daemons constantly write logs/timers, and any such page inside the
 * destination range would break staging verification (observed: verify mismatch
 * at a live log page) or wake up and crash later.  SIGSTOP is delivered at the
 * next return to user mode; kernel threads keep running. */
static void freeze_all(void)
{
	if (getenv("IDU_GUARD_NOFREEZE")) return;
	if (kill(-1, SIGSTOP) == 0) {
		g_frozen = 1;
		printf("[guard] froze all other processes (SIGSTOP) (t=%lldms)\n", rel_ms());
	} else {
		printf("[guard] warning: freeze kill(-1,SIGSTOP) failed: %s\n", strerror(errno));
	}
}

static void restore_and_thaw(void)
{
	if (g_orig_min_free > 0) {
		write_long_file("/proc/sys/vm/min_free_kbytes", g_orig_min_free);
		g_orig_min_free = -1;
	}
	if (g_frozen) {
		g_frozen = 0;
		if (kill(-1, SIGCONT) == 0)
			printf("[guard] thawed all processes (SIGCONT)\n");
	}
}

static int init_ranges(const char *kit)
{
	for (unsigned i = 0; i < NRANGES; i++) {
		char path[256];
		struct stat st;
		snprintf(path, sizeof path, "%s/%s", kit, ranges[i].file);
		if (stat(path, &st) < 0) {
			printf("[guard] stat %s failed: %s\n", path, strerror(errno));
			return -1;
		}
		ranges[i].size = (size_t)st.st_size;
		ranges[i].pages = (ranges[i].size + 4095) / 4096;
	}
	return 0;
}

static int copy_self(const char *dst)
{
	int in = open("/proc/self/exe", O_RDONLY);
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	char buf[65536];
	ssize_t n;
	if (in < 0 || out < 0) { perror("open copy"); if (in >= 0) close(in); if (out >= 0) close(out); return -1; }
	while ((n = read(in, buf, sizeof buf)) > 0) {
		ssize_t off = 0;
		while (off < n) {
			ssize_t w = write(out, buf + off, n - off);
			if (w <= 0) { perror("write copy"); close(in); close(out); return -1; }
			off += w;
		}
	}
	if (n < 0) { perror("read self"); close(in); close(out); return -1; }
	fchmod(out, 0755);
	close(in);
	close(out);
	return 0;
}

/* Fill every page with a recognisable tag.  volatile keeps the stores alive. */
static void fill_pat(void *base, size_t pages, uint64_t m1, uint64_t m2)
{
	volatile unsigned char *b = (volatile unsigned char *)base;
	for (size_t i = 0; i < pages; i++) {
		volatile struct pat *p = (volatile struct pat *)(b + i * 4096);
		p->m1 = m1;
		p->m2 = m2;
		p->idx = (uint64_t)i;
		p->nonce = g_nonce;
	}
}

/* Pin the mapping so compaction cannot migrate our pages out of the staging ranges. */
static void lock_mapping(void *p, size_t len, const char *what)
{
	struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
	setrlimit(RLIMIT_MEMLOCK, &rl);
	if (mlock(p, len) < 0)
		printf("[guard] warning: mlock %s (%zu MB) failed: %s\n", what, len >> 20, strerror(errno));
	else
		printf("[guard] mlocked %s (%zu MB)\n", what, len >> 20);
}

static int is_guard_page(const unsigned char *page, size_t guard_pages, size_t *idx)
{
	const struct pat *p = (const struct pat *)page;
	if (p->m1 == M1 && p->m2 == M2 && p->nonce == g_nonce && p->idx < guard_pages) {
		if (idx) *idx = (size_t)p->idx;
		return 1;
	}
	return 0;
}

static int is_canary_page(const unsigned char *page, size_t canary_pages)
{
	const struct pat *p = (const struct pat *)page;
	return p->m1 == C1 && p->m2 == C2 && p->nonce == g_nonce && p->idx < canary_pages;
}

/* Identify whether a physical page lies in one of the staging ranges. */
static int target_id(uint64_t pa)
{
	for (unsigned i = 0; i < NRANGES; i++)
		if (pa >= ranges[i].pa && pa < ranges[i].pa + ranges[i].size)
			return (int)i + 1;
	return 0;
}

struct self_info {
	long resident;
	long in_target;
	long per_range[NRANGES];
	uint64_t sample_pa, sample_va;
	char sample_vma[128];
};

/* Walk our own page tables via /proc/self/pagemap and report resident pages that
 * sit inside the staging ranges.  The staging child uses this to refuse to fire
 * if its own code/data/stack lies in the blast radius. */
static int self_pagemap_scan(struct self_info *si)
{
	memset(si, 0, sizeof *si);
	si->resident = -1;
	FILE *mf = fopen("/proc/self/maps", "r");
	int pm = open("/proc/self/pagemap", O_RDONLY);
	if (!mf || pm < 0) {
		/* This vendor kernel is built with CONFIG_PROC_PAGE_MONITOR=n. */
		if (mf) fclose(mf);
		if (pm >= 0) close(pm);
		return -1;
	}
	char line[512];
	while (fgets(line, sizeof line, mf)) {
		unsigned long long a, b;
		char perms[8] = "";
		if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) != 3) continue;
		if (!strchr(perms, 'r') && !strchr(perms, 'w')) continue;
		if (b <= a) continue;
		if (g_excl[0][1] && a >= g_excl[0][0] && a < g_excl[0][1]) continue;
		if (g_excl[1][1] && a >= g_excl[1][0] && a < g_excl[1][1]) continue;
		unsigned long long np = (b - a) / 4096, done = 0;
		off_t base = (off_t)((a / 4096) * 8);
		uint64_t ent[1024];
		while (done < np) {
			unsigned long long chunk = np - done;
			if (chunk > 1024) chunk = 1024;
			ssize_t nb = pread(pm, ent, (size_t)chunk * 8, base + (off_t)(done * 8));
			if (nb <= 0) break;
			unsigned long long got = (unsigned long long)nb / 8;
			for (unsigned long long j = 0; j < got; j++) {
				uint64_t e = ent[j];
				if (!(e & (1ULL << 63))) continue;
				si->resident++;
				uint64_t pa = (e & ((1ULL << 55) - 1)) << 12;
				int t = target_id(pa);
				if (!t) continue;
				si->in_target++;
				si->per_range[t - 1]++;
				if (!si->sample_pa) {
					si->sample_pa = pa;
					si->sample_va = a + (done + j) * 4096;
					char *p = strchr(line, '/');
					if (!p) p = strchr(line, '\n');
					if (p && *p == '\n') p = NULL;
					snprintf(si->sample_vma, sizeof si->sample_vma, "%s @%s",
						 perms, p ? p : "anon");
				}
			}
			done += got;
			if (got < chunk) break;
		}
	}
	close(pm);
	fclose(mf);
	return 0;
}

static void log_self_info(const char *who, const struct self_info *si)
{
	if (si->resident < 0) {
		printf("[%s] pagemap self-check unavailable (CONFIG_PROC_PAGE_MONITOR=n) - skipped\n", who);
		return;
	}
	printf("[%s] self pagemap: resident=%ld in_target=%ld (Image=%ld DTB=%ld desc=%ld)\n",
	       who, si->resident, si->in_target, si->per_range[0], si->per_range[1], si->per_range[2]);
	if (si->in_target)
		printf("[%s] SELF-IN-TARGET sample: va=%#llx pa=%#llx %s\n",
		       who, (unsigned long long)si->sample_va,
		       (unsigned long long)si->sample_pa, si->sample_vma);
}

struct scan_totals {
	size_t total, guard, canary, foreign;
};

/* In --check mode, remember foreign pages so we can re-read them a second later
 * and report which of them are being actively modified by a live owner. */
struct fpage { unsigned long long pa; const char *name; uint64_t hash; };
static struct fpage g_fpages[8192];
static size_t g_nfpages;

static uint64_t page_hash(const unsigned char *p, size_t n)
{
	uint64_t h = 1469598103934665603ULL;
	for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
	return h;
}

/* Read-only scan of the destination ranges.  pass==1 records guard page indices in
 * tmap; pass==2 also recognises canary pages and prints foreign ranges. */
static void scan_ranges(int fd, int pass, unsigned char *tmap, size_t guard_pages,
			size_t canary_pages, struct scan_totals *tot)
{
	unsigned char page[4096];
	memset(tot, 0, sizeof *tot);
	size_t nrange = 0, total_foreign_ranges = 0;
	struct { unsigned long long a, b; } fr[16];
	unsigned long long cur_a = 0, cur_b = 0;
	int have_cur = 0;

	for (unsigned r = 0; r < NRANGES; r++) {
		size_t g = 0, c = 0, f = 0;
		int samples = 0;
		for (size_t i = 0; i < ranges[r].pages; i++) {
			unsigned long long pa = ranges[r].pa + (unsigned long long)i * 4096;
			ssize_t n = pread(fd, page, sizeof page, (off_t)pa);
			size_t idx = 0;
			if (n != (ssize_t)sizeof page) {
				if (f < 2)
					printf("[guard] pass%d %s page %zu pa=%#llx: pread n=%zd errno=%d\n",
					       pass, ranges[r].name, i, pa, n, errno);
				/* treat unreadable as foreign */
				if (have_cur && cur_b + 4096 == pa) cur_b = pa;
				else { if (have_cur) { if (nrange < 16) fr[nrange++] = (typeof(fr[0])){cur_a, cur_b}; else total_foreign_ranges++; } cur_a = cur_b = pa; have_cur = 1; }
				f++;
				continue;
			}
			if (is_guard_page(page, guard_pages, &idx)) {
				g++;
				if (tmap) tmap[idx >> 3] |= (unsigned char)(1u << (idx & 7));
				if (have_cur) {
					if (nrange < 16) fr[nrange++] = (typeof(fr[0])){cur_a, cur_b};
					else total_foreign_ranges++;
					have_cur = 0;
				}
			} else if (pass >= 2 && is_canary_page(page, canary_pages)) {
				c++;
				if (have_cur) {
					if (nrange < 16) fr[nrange++] = (typeof(fr[0])){cur_a, cur_b};
					else total_foreign_ranges++;
					have_cur = 0;
				}
			} else {
				f++;
				if (pass >= 2 && g_nfpages < sizeof g_fpages / sizeof g_fpages[0]) {
					g_fpages[g_nfpages].pa = pa;
					g_fpages[g_nfpages].name = ranges[r].name;
					g_fpages[g_nfpages].hash = page_hash(page, sizeof page);
					g_nfpages++;
				}
				if (have_cur && cur_b + 4096 == pa) {
					cur_b = pa;
				} else {
					if (have_cur) {
						if (nrange < 16) fr[nrange++] = (typeof(fr[0])){cur_a, cur_b};
						else total_foreign_ranges++;
					}
					cur_a = cur_b = pa;
					have_cur = 1;
				}
				if (pass >= 2 && samples < 2) {
					printf("[guard] foreign sample %s pa=%#llx: ", ranges[r].name, pa);
					for (int k = 0; k < 16; k++) printf("%02x", page[k]);
					printf("\n");
					samples++;
				}
			}
		}
		printf("[guard] pass%d %-5s PA %#llx pages=%zu guard=%zu canary=%zu foreign=%zu\n",
		       pass, ranges[r].name, ranges[r].pa, ranges[r].pages, g, c, f);
		tot->total += ranges[r].pages;
		tot->guard += g;
		tot->canary += c;
		tot->foreign += f;
	}
	if (have_cur) {
		if (nrange < 16) fr[nrange++] = (typeof(fr[0])){cur_a, cur_b};
		else total_foreign_ranges++;
	}
	printf("[guard] pass%d totals: pages=%zu guard=%zu canary=%zu foreign=%zu (t=%lldms)\n",
	       pass, tot->total, tot->guard, tot->canary, tot->foreign, rel_ms());
	if (pass >= 2) {
		if (nrange) {
			printf("[guard] foreign ranges:");
			for (size_t i = 0; i < nrange; i++)
				printf(" %#llx-%#llx(%llu)", fr[i].a, fr[i].b,
				       (fr[i].b - fr[i].a) / 4096 + 1);
			if (total_foreign_ranges)
				printf(" ... +%zu more", total_foreign_ranges);
			printf("\n");
		}
	}
}

/* Dry-run diagnostic: while the dry child holds its 8 MB 0x5a-filled buffer,
 * scan the destination ranges through /dev/mem for 0x5a-filled pages.  Any hit
 * would mean the released safe pool is not where the child's allocations come
 * from and the guard design needs tightening. */
static void scan_dry_marker(void)
{
	int fd = open("/dev/mem", O_RDONLY);
	if (fd < 0) {
		printf("[guard] dry marker scan: open /dev/mem: %s\n", strerror(errno));
		return;
	}
	unsigned char page[4096];
	size_t tot = 0, per[NRANGES];
	memset(per, 0, sizeof per);
	for (unsigned r = 0; r < NRANGES; r++) {
		for (size_t i = 0; i < ranges[r].pages; i++) {
			off_t pa = (off_t)(ranges[r].pa + (unsigned long long)i * 4096);
			if (pread(fd, page, sizeof page, pa) != (ssize_t)sizeof page) continue;
			int all = 1;
			for (int k = 0; k < 64; k++) if (page[k] != 0x5a) { all = 0; break; }
			if (all) {
				if (per[r] < 4)
					printf("[guard] dry marker page %s PA %#llx\n",
					       ranges[r].name, (unsigned long long)pa);
				tot++; per[r]++;
			}
		}
	}
	close(fd);
	printf("[guard] dry child 0x5a pages in target: total=%zu (Image=%zu DTB=%zu desc=%zu)\n",
	       tot, per[0], per[1], per[2]);
}

/* ------------------------- child: stage + verify + fire ------------------------- */

static int read_full(int fd, unsigned char *buf, size_t len, off_t off)
{
	size_t got = 0;
	while (got < len) {
		ssize_t n = pread(fd, buf + got, len - got, off + (off_t)got);
		if (n <= 0) return -1;
		got += (size_t)n;
	}
	return 0;
}

static int child_mode(const char *kit)
{
	long long t0 = now_ms();
	const char *dry = getenv("IDU_GUARD_DRY");
	if (init_ranges(kit) < 0) return 1;
	printf("[fire] child running pid=%d kit=%s (t=%lldms)\n", (int)getpid(), kit, now_ms() - t0);
	if (dry && *dry) {
		/* Exercise the same allocation pattern as the real child: grab 8 MB of
		 * anonymous memory and confirm via pagemap that none of it, nor our own
		 * text/data/stack, landed inside the staging ranges. */
		size_t dry_len = 8u << 20;
		unsigned char *b = malloc(dry_len);
		if (b) memset(b, 0x5a, dry_len);
		struct self_info si;
		int have_pm = self_pagemap_scan(&si) == 0;
		log_self_info("fire", &si);
		const char *hold = getenv("IDU_GUARD_HOLD_S");
		int hold_s = hold ? atoi(hold) : 3;
		if (hold_s > 0) {
			printf("[fire] dry-run holding %ds for inspection (MemFree=%ld kB)\n",
			       hold_s, memfree_kb());
			sleep((unsigned)hold_s);
		}
		printf("[fire] dry-run requested - not staging/firing; MemFree=%ld kB; %s\n",
		       memfree_kb(), (have_pm && si.in_target) ? "FAIL: child pages in target"
		       : "pagemap unavailable - parent will scan target for 0x5a pages");
		free(b);
		return (have_pm && si.in_target) ? 3 : 0;
	}

	int dmem = open("/dev/mem", O_RDWR);
	if (dmem < 0) { printf("[fire] open /dev/mem: %s\n", strerror(errno)); return 1; }
	unsigned char *buf = malloc(CHUNK);
	unsigned char *buf2 = malloc(CHUNK);
	if (!buf || !buf2) { printf("[fire] malloc failed\n"); close(dmem); return 1; }

	/* Refuse to clobber ourselves: bail out before staging if any of the child's
	 * resident pages are inside the destination ranges. */
	struct self_info si;
	int have_pm = self_pagemap_scan(&si) == 0;
	log_self_info("fire", &si);
	if (have_pm && si.in_target > 0) {
		printf("[fire] ABORT: %ld child pages lie in the staging ranges - not staging\n",
		       si.in_target);
		free(buf); free(buf2); close(dmem);
		return 2;
	}

	/* ---- stage ---- */
	for (unsigned i = 0; i < NRANGES; i++) {
		char path[256];
		snprintf(path, sizeof path, "%s/%s", kit, ranges[i].file);
		int s = open(path, O_RDONLY);
		if (s < 0) { printf("[fire] open %s: %s\n", path, strerror(errno)); close(dmem); return 1; }
		long long off = 0;
		ssize_t n;
		int err = 0;
		while ((n = read(s, buf, CHUNK)) > 0) {
			size_t done = 0;
			while (done < (size_t)n) {
				ssize_t w = pwrite(dmem, buf + done, (size_t)n - done,
						   (off_t)(ranges[i].pa + (unsigned long long)off + done));
				if (w <= 0) {
					printf("[fire] pwrite %s at %#llx: %s\n", ranges[i].name,
					       (unsigned long long)(ranges[i].pa + off + done), strerror(errno));
					err = 1;
					break;
				}
				done += (size_t)w;
			}
			if (err) break;
			posix_fadvise(s, (off_t)off, n, POSIX_FADV_DONTNEED);
			off += n;
		}
		if (n < 0) { printf("[fire] read %s at %lld: %s\n", path, off, strerror(errno)); err = 1; }
		close(s);
		if (err || (size_t)off != ranges[i].size) {
			printf("[fire] STAGE FAILED %s: wrote %lld of %zu bytes\n", ranges[i].name, off, ranges[i].size);
			close(dmem); return 1;
		}
		printf("[fire] staged %-12s -> %#llx  %lld bytes (t=%lldms)\n",
		       ranges[i].name, ranges[i].pa, off, now_ms() - t0);
	}

	/* ---- verify every byte ---- */
	for (unsigned i = 0; i < NRANGES; i++) {
		char path[256];
		snprintf(path, sizeof path, "%s/%s", kit, ranges[i].file);
		int s = open(path, O_RDONLY);
		if (s < 0) { printf("[fire] open %s for verify: %s\n", path, strerror(errno)); close(dmem); return 1; }
		long long off = 0;
		ssize_t n;
		int ok = 1;
		while ((n = read(s, buf2, CHUNK)) > 0) {
			if (read_full(dmem, buf, (size_t)n, (off_t)(ranges[i].pa + (unsigned long long)off)) < 0) {
				printf("[fire] pread %s at %#llx: %s\n", ranges[i].name,
				       (unsigned long long)(ranges[i].pa + off), strerror(errno));
				ok = 0;
				break;
			}
			if (memcmp(buf, buf2, (size_t)n)) {
				for (ssize_t k = 0; k < n; k++) {
					if (buf[k] != buf2[k]) {
						printf("[fire] VERIFY MISMATCH %s at +%lld (PA %#llx) src=%02x mem=%02x\n",
						       ranges[i].name, off + k,
						       (unsigned long long)(ranges[i].pa + off + k),
						       buf2[k], buf[k]);
						break;
					}
				}
				ok = 0;
				break;
			}
			posix_fadvise(s, (off_t)off, n, POSIX_FADV_DONTNEED);
			off += n;
		}
		if (n < 0) { printf("[fire] read %s for verify at %lld: %s\n", path, off, strerror(errno)); ok = 0; }
		close(s);
		if (!ok || (size_t)off != ranges[i].size) {
			printf("[fire] VERIFY FAILED %s (checked %lld of %zu bytes)\n", ranges[i].name, off, ranges[i].size);
			close(dmem); return 1;
		}
		printf("[fire] verified %-11s %#llx  %lld bytes ok (t=%lldms)\n",
		       ranges[i].name, ranges[i].pa, off, now_ms() - t0);
	}
	close(dmem);

	/* Re-check just before the irreversible step: allocations made during
	 * staging (ko buffer, libc structures) must not be in the blast radius. */
	have_pm = self_pagemap_scan(&si) == 0;
	log_self_info("fire", &si);
	if (have_pm && si.in_target > 0) {
		printf("[fire] ABORT: %ld child pages moved into the staging ranges - not firing\n",
		       si.in_target);
		return 2;
	}

	/* ---- fire ---- */
	char kpath[256];
	struct stat st;
	snprintf(kpath, sizeof kpath, "%s/pty_owrt2.ko", kit);
	int kfd = open(kpath, O_RDONLY);
	if (kfd < 0 || fstat(kfd, &st) < 0) { printf("[fire] open %s: %s\n", kpath, strerror(errno)); return 1; }
	unsigned char *ko = malloc((size_t)st.st_size);
	if (!ko) { printf("[fire] malloc ko failed\n"); close(kfd); return 1; }
	ssize_t rd = 0, rn;
	while (rd < st.st_size && (rn = read(kfd, ko + rd, (size_t)(st.st_size - rd))) > 0) rd += rn;
	close(kfd);
	if (rd != st.st_size) { printf("[fire] short read of %s\n", kpath); return 1; }
	printf("[fire] firing SMC via init_module (%ld bytes) (t=%lldms)\n", (long)st.st_size, now_ms() - t0);
	errno = 0;
	long rc = syscall(SYS_init_module, ko, (unsigned long)st.st_size, "");
	int e = errno;
	printf("[fire] init_module returned rc=%ld errno=%d (%s) after %lld ms - SMC did not take over\n",
	       rc, e, strerror(e), now_ms() - t0);
	return 1;
}

/* ---------------------------------- main ---------------------------------- */

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	g_t0 = now_ms();
	long long t0 = g_t0;
	g_nonce = make_nonce();

	if (argc > 1 && !strcmp(argv[1], "--child"))
		return child_mode(argc > 2 ? argv[2] : DEFAULT_KIT);

	int check_mode = 0;
	const char *kit = getenv("IDU_KIT");
	if (!kit || !*kit) kit = DEFAULT_KIT;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) check_mode = 1;
		else kit = argv[i];
	}
	g_kit = kit;

	printf("[guard] idu_guard start pid=%d kit=%s check=%d\n", (int)getpid(), kit, check_mode);
	if (init_ranges(kit) < 0) return 1;
	size_t total_target = 0;
	for (unsigned i = 0; i < NRANGES; i++) {
		printf("[guard] target %-5s PA %#llx size=%zu pages=%zu\n",
		       ranges[i].name, ranges[i].pa, ranges[i].size, ranges[i].pages);
		total_target += ranges[i].pages;
	}

	atexit(restore_and_thaw);
	tune_min_free();
	if (!check_mode) freeze_all();
	sync();
	if (drop_caches() < 0) printf("[guard] warning: drop_caches failed: %s\n", strerror(errno));
	long mf = memfree_kb();
	if (mf < 0) { printf("[guard] cannot read MemFree\n"); return 1; }
	long long guard_kb = (long long)mf - GUARD_RESERVE_KB;
	if (guard_kb < 16384) {
		printf("[guard] not enough free memory (MemFree=%ld kB, reserve=%ld kB)\n", mf, GUARD_RESERVE_KB);
		return 1;
	}
	size_t guard_bytes = (size_t)((guard_kb * 1024) & ~4095LL);
	size_t guard_pages = guard_bytes / 4096;
	if (guard_pages < total_target) {
		printf("[guard] guard too small (%zu pages < target %zu pages)\n", guard_pages, total_target);
		return 1;
	}

	/* bitmap of guard indices that live in the destination ranges */
	size_t tmap_bytes = guard_pages / 8 + 1;
	unsigned char *tmap = calloc(1, tmap_bytes);
	if (!tmap) { printf("[guard] calloc tmap failed\n"); return 1; }

	unsigned char *g = mmap(NULL, guard_bytes, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (g == MAP_FAILED) { printf("[guard] mmap guard failed: %s\n", strerror(errno)); return 1; }
	madvise(g, guard_bytes, MADV_NOHUGEPAGE);
#ifdef MADV_DONTFORK
	madvise(g, guard_bytes, MADV_DONTFORK);
#endif
	fill_pat(g, guard_pages, M1, M2);
	g_excl[0][0] = (uintptr_t)g;
	g_excl[0][1] = (uintptr_t)g + guard_bytes;
	lock_mapping(g, guard_bytes, "guard");
	printf("[guard] guard=%zu MB (%zu pages) reserve=%ld kB; MemFree now=%ld kB (t=%lldms)\n",
	       guard_bytes >> 20, guard_pages, GUARD_RESERVE_KB, memfree_kb(), now_ms() - t0);

	int dm = open("/dev/mem", O_RDONLY);
	if (dm < 0) { printf("[guard] open /dev/mem: %s\n", strerror(errno)); return 1; }

	struct scan_totals t1, t2;
	scan_ranges(dm, 1, tmap, guard_pages, 0, &t1);
	memset(&t2, 0, sizeof t2);

	/* Canary: soak up the remaining free pages so no free destination page is left
	 * available to the child's allocations; pages claimed by the canary stay owned
	 * by this parent for the whole staging phase. */
	long mf2 = memfree_kb();
	long long can_kb = (long long)mf2 - FINAL_RESERVE_KB;
	unsigned char *can = NULL;
	size_t can_bytes = 0, can_pages = 0;
	if (can_kb >= 256) {
		can_bytes = (size_t)((can_kb * 1024) & ~4095LL);
		can_pages = can_bytes / 4096;
		can = mmap(NULL, can_bytes, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (can == MAP_FAILED) {
			can = NULL; can_pages = 0;
			printf("[guard] canary mmap failed: %s\n", strerror(errno));
		} else {
			madvise(can, can_bytes, MADV_NOHUGEPAGE);
#ifdef MADV_DONTFORK
			madvise(can, can_bytes, MADV_DONTFORK);
#endif
			fill_pat(can, can_pages, C1, C2);
			g_excl[1][0] = (uintptr_t)can;
			g_excl[1][1] = (uintptr_t)can + can_bytes;
			lock_mapping(can, can_bytes, "canary");
			printf("[guard] canary=%zu MB (%zu pages) MemFree now=%ld kB (t=%lldms)\n",
			       can_bytes >> 20, can_pages, memfree_kb(), now_ms() - t0);
		}
	} else {
		printf("[guard] canary skipped (MemFree=%ld kB)\n", mf2);
	}
	scan_ranges(dm, 2, tmap, guard_pages, can_pages, &t2);

	if (check_mode) {
		/* Re-read every foreign page after a short pause: pages whose content
		 * changes belong to a live writer (tmpfs log, process data, ...) and
		 * would break the staging verification if they lie in the target range. */
		unsigned char page[4096];
		size_t changed = 0, reread_err = 0, shown = 0;
		sleep(1);
		for (size_t i = 0; i < g_nfpages; i++) {
			ssize_t n = pread(dm, page, sizeof page, (off_t)g_fpages[i].pa);
			if (n != (ssize_t)sizeof page) { reread_err++; continue; }
			uint64_t h = page_hash(page, sizeof page);
			if (h != g_fpages[i].hash) {
				changed++;
				if (shown < 8) {
					printf("[guard] ACTIVE foreign page %s pa=%#llx changed; now: ",
					       g_fpages[i].name, g_fpages[i].pa);
					for (int k = 0; k < 24; k++) printf("%02x", page[k]);
					printf(" |");
					for (int k = 0; k < 24; k++) {
						unsigned char c = page[k];
						putchar(c >= 32 && c < 127 ? c : '.');
					}
					printf("|\n");
					shown++;
				}
				g_fpages[i].hash = h;
			}
		}
		printf("[guard] foreign stability: total=%zu changed_in_1s=%zu reread_err=%zu\n",
		       g_nfpages, changed, reread_err);
		printf("[guard] check complete: guard=%zu canary=%zu foreign=%zu active=%zu (t=%lldms)\n",
		       t2.guard, t2.canary, t2.foreign, changed, now_ms() - t0);
		close(dm);
		if (can) munmap(can, can_bytes);
		munmap(g, guard_bytes);
		return t2.foreign ? 2 : 0;
	}
	close(dm);

	/* Release guard pages that are NOT in the destination ranges: they form a
	 * safe pool for the child and its buffers/page cache. */
	size_t want = (size_t)RELEASE_MB * 256;
	size_t released = 0;
	int lasterr = 0;
	for (size_t i = 0; i < guard_pages && released < want; i++) {
		if (tmap[i >> 3] & (1u << (i & 7))) continue;
		/* Unmap one safe guard page: releases its physical page to the
		 * allocator; destination-range pages stay mapped and mlocked. */
		if (munmap(g + i * 4096, 4096) == 0) released++;
		else lasterr = errno;
	}
	printf("[guard] released %zu safe pages (%zu MB) for child; MemFree=%ld kB errno=%d (t=%lldms)\n",
	       released, released / 256, memfree_kb(), lasterr, now_ms() - t0);

	/* Does the guard owner itself have anything in the blast radius?  If it does
	 * the staging overwrite can kill it and release guard+canary mid-stage. */
	struct self_info psi;
	if (self_pagemap_scan(&psi) == 0) log_self_info("guard", &psi);

	char cpath[96];
	snprintf(cpath, sizeof cpath, "/tmp/.idu_guard_child_%d", (int)getpid());
	if (copy_self(cpath) < 0) { printf("[guard] copy self failed\n"); return 1; }
	printf("[guard] fresh child copy -> %s (t=%lldms)\n", cpath, now_ms() - t0);

	pid_t pid = fork();
	if (pid < 0) { printf("[guard] fork failed: %s\n", strerror(errno)); unlink(cpath); return 1; }
	if (pid == 0) {
		/* Give the parent time to block in waitpid (its code may be in the
		 * staging range and must not be executing when the child fires). */
		usleep(300000);
		execl(cpath, "idu_guard_child", "--child", kit, (char *)NULL);
		printf("[guard] execl %s failed: %s\n", cpath, strerror(errno));
		_exit(127);
	}

	/* In dry-run mode the child holds its 0x5a buffer briefly so the parent can
	 * verify that none of the child's allocations landed in the target ranges. */
	const char *dryenv = getenv("IDU_GUARD_DRY");
	if (dryenv && *dryenv) {
		sleep(1);
		scan_dry_marker();
	}

	int st = 0;
	waitpid(pid, &st, 0);
	if (WIFEXITED(st)) {
		printf("[guard] child exited normally code=%d (t=%lldms)\n", WEXITSTATUS(st), now_ms() - t0);
		unlink(cpath);
		return WEXITSTATUS(st) ? 1 : 0;
	}
	if (WIFSIGNALED(st)) {
		printf("[guard] child KILLED by signal %d (%s) (t=%lldms)\n",
		       WTERMSIG(st), strsignal(WTERMSIG(st)), now_ms() - t0);
		unlink(cpath);
		return 1;
	}
	printf("[guard] child status=%d (t=%lldms)\n", st, now_ms() - t0);
	unlink(cpath);
	return 1;
}
