/* A faster drop-in for makefun-diff 1.0.0, as a native N-API addon.
 *
 * run({ old, new }) returns exactly makefun-diff 1.0.0's patch of the two
 * texts, for every input — same lines, same edit script, same hunks — only
 * faster. It is the same algorithm as the repository's solve.js (Myers's
 * greedy search with the reference's tie-break, deletion when both
 * candidates reach one point), written in C: lines are interned once to
 * integer ids, the search runs over plain int32 rows with no allocation in
 * the hot loop, every row is kept in one flat buffer so the edit script is
 * recovered by backtracking, and the patch is formatted with the
 * reference's own hunk rule.
 *
 * Built with N-API version 8 only, so it loads on Node 22 (the harness)
 * and newer. No file or network access, no clock, no randomness: the same
 * input always returns the same string. If a case's edit distance grows
 * past the trace cap below, it reports an error and the JavaScript
 * fallback in solve.js answers instead.
 */
#define NAPI_VERSION 8
#include <node_api.h>

#include <cpuid.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ lines */

/* A line: its span in the text, the span including the trailing '\n' when
 * the line has one. Two lines are equal exactly when their spans are equal
 * code units, the '\n' (or its absence) included. */
typedef struct {
  const uint16_t *p;
  int32_t len; /* code units, '\n' included when has_nl */
  int has_nl;
} Line;

/* Split text (length units of UTF-16) after every '\n'. Returns the line
 * count, or -1 on allocation failure. */
static int32_t tokenize(const uint16_t *text, int32_t units, Line **out) {
  int32_t cap = 1024;
  int32_t n = 0;
  Line *lines = (Line *)malloc((size_t)cap * sizeof(Line));
  if (!lines) return -1;
  int32_t start = 0;
  for (int32_t i = 0; i < units; i++) {
    if (text[i] == (uint16_t)'\n') {
      if (n == cap) {
        cap *= 2;
        Line *grown = (Line *)realloc(lines, (size_t)cap * sizeof(Line));
        if (!grown) { free(lines); return -1; }
        lines = grown;
      }
      lines[n].p = text + start;
      lines[n].len = (i + 1) - start;
      lines[n].has_nl = 1;
      n++;
      start = i + 1;
    }
  }
  if (start < units) {
    if (n == cap) {
      cap *= 2;
      Line *grown = (Line *)realloc(lines, (size_t)cap * sizeof(Line));
      if (!grown) { free(lines); return -1; }
      lines = grown;
    }
    lines[n].p = text + start;
    lines[n].len = units - start;
    lines[n].has_nl = 0;
    n++;
  }
  *out = lines;
  return n;
}

/* ------------------------------------------------------------- interning */

/* FNV-1a over a line's code units plus its length (the length keeps a line
 * ending in '\n' distinct from the same content without one). */
static uint64_t line_hash(const uint16_t *p, int32_t len) {
  uint64_t h = 1469598103934665603ULL;
  h ^= (uint64_t)(uint32_t)len;
  h *= 1099511628211ULL;
  for (int32_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

typedef struct {
  uint64_t hash;
  const uint16_t *p;
  int32_t len;
  int32_t id;
  int used;
} Slot;

typedef struct {
  Slot *slots;
  size_t cap; /* power of two */
  size_t used;
  int32_t next_id;
} Intern;

static int intern_init(Intern *t, size_t cap) {
  t->slots = (Slot *)calloc(cap, sizeof(Slot));
  if (!t->slots) return -1;
  t->cap = cap;
  t->used = 0;
  t->next_id = 0;
  return 0;
}

static void intern_free(Intern *t) { free(t->slots); t->slots = NULL; }

/* The id of a line, interning it when new. -1 on allocation failure. */
static int32_t intern_get(Intern *t, const uint16_t *p, int32_t len) {
  uint64_t h = line_hash(p, len);
  if ((t->used + 1) * 10 > t->cap * 7) {
    size_t ncap = t->cap * 2;
    Slot *nslots = (Slot *)calloc(ncap, sizeof(Slot));
    if (!nslots) return -1;
    for (size_t i = 0; i < t->cap; i++) {
      if (!t->slots[i].used) continue;
      size_t j = t->slots[i].hash & (ncap - 1);
      while (nslots[j].used) j = (j + 1) & (ncap - 1);
      nslots[j] = t->slots[i];
    }
    free(t->slots);
    t->slots = nslots;
    t->cap = ncap;
  }
  size_t j = h & (t->cap - 1);
  while (1) {
    Slot *s = &t->slots[j];
    if (!s->used) {
      s->used = 1;
      s->hash = h;
      s->p = p;
      s->len = len;
      s->id = t->next_id++;
      t->used++;
      return s->id;
    }
    if (s->hash == h && s->len == len && memcmp(s->p, p, (size_t)len * 2) == 0)
      return s->id;
    j = (j + 1) & (t->cap - 1);
  }
}

/* ----------------------------------------------------------------- Myers */

/* A trace row holds, for k = -d..d in steps of 2, the furthest old position
 * reached on that diagonal, stored shifted by 2 (so 1 means x = -1, and 0
 * means the diagonal was not reached). Row d starts at offset d*(d+1)/2 in
 * the flat buffer, which is zeroed, so an unwritten entry reads as 0. */
typedef struct {
  int32_t *buf;   /* flat rows */
  size_t cap;     /* entries allocated */
  size_t len;     /* entries written */
} Trace;

static int trace_reserve(Trace *t, size_t need) {
  if (need <= t->cap) return 0;
  size_t ncap = t->cap ? t->cap : (1u << 18);
  while (ncap < need) ncap *= 2;
  int32_t *nbuf = (int32_t *)realloc(t->buf, ncap * sizeof(int32_t));
  if (!nbuf) return -1;
  memset(nbuf + t->cap, 0, (ncap - t->cap) * sizeof(int32_t));
  t->buf = nbuf;
  t->cap = ncap;
  return 0;
}

static size_t row_off(int32_t d) { return (size_t)d * (size_t)(d + 1) / 2; }

/* The edit distance is capped: past it the trace would grow too large and
 * the JavaScript fallback answers instead. Real cases sit near 4000. */
#define TRACE_DEPTH_CAP 12000

/* Runs of the edit script, collected backwards then reversed by the caller.
 * kinds: 0 keep, 1 delete, 2 insert. */
typedef struct {
  uint8_t *kind;
  int32_t *count;
  int32_t len;
  int32_t cap;
} Runs;

static int runs_push(Runs *r, int kind, int32_t count) {
  if (count == 0) return 0;
  if (r->len > 0 && r->kind[r->len - 1] == kind) {
    r->count[r->len - 1] += count;
    return 0;
  }
  if (r->len == r->cap) {
    int32_t ncap = r->cap ? r->cap * 2 : 64;
    uint8_t *nk = (uint8_t *)realloc(r->kind, (size_t)ncap);
    int32_t *nc = (int32_t *)realloc(r->count, (size_t)ncap * sizeof(int32_t));
    if (!nk || !nc) return -1;
    r->kind = nk;
    r->count = nc;
    r->cap = ncap;
  }
  r->kind[r->len] = (uint8_t)kind;
  r->count[r->len] = count;
  r->len++;
  return 0;
}

/* The runs of the edit script of a's middle slice into b's, by the
 * reference's rule. a and b hold interned ids; the slices start at a_off /
 * b_off and hold n / m lines. Returns 0, or -1 on allocation failure, or -2
 * when the distance passes the trace cap. The runs come out in order. */
static int edit_runs(const int32_t *a, int32_t a_off, int32_t n,
                     const int32_t *b, int32_t b_off, int32_t m,
                     Runs *runs) {
  if (n == 0 && m == 0) return 0;
  Trace tr = {NULL, 0, 0};
  if (trace_reserve(&tr, 1) != 0) return -1;
  /* Depth 0: the snake from before both texts' first lines. */
  int32_t x = -1;
  int32_t y = -1;
  while (x + 1 < n && y + 1 < m && a[a_off + x + 1] == b[b_off + y + 1]) {
    x++;
    y++;
  }
  tr.buf[0] = x + 2;
  tr.len = 1;
  if (x + 1 >= n && y + 1 >= m) return 0;
  int32_t depth = -1;
  int32_t k_final = 0;
  for (int32_t d = 1; d <= n + m; d++) {
    if (d > TRACE_DEPTH_CAP) {
      free(tr.buf);
      return -2;
    }
    if (trace_reserve(&tr, row_off(d) + (size_t)d + 1) != 0) {
      free(tr.buf);
      return -1;
    }
    size_t prev_off = row_off(d - 1);
    size_t cur_off = row_off(d);
    int done = 0;
    for (int32_t j = 0, k = -d; j <= d; j++, k += 2) {
      int32_t rm = j - 1 >= 0 ? tr.buf[prev_off + (size_t)j - 1] : 0;
      int32_t ad = j < d ? tr.buf[prev_off + (size_t)j] : 0;
      /* rm/ad are shifted (v = x + 2, 0 = unreached). The deletion
       * candidate reaches rm - 1 into the old text, the insertion ad - 2. */
      int can_remove = rm != 0 && rm - 1 < n;
      int can_add = ad != 0 && ad - 2 - k < m;
      if (!can_remove && !can_add) continue;
      int32_t by_del = can_remove ? rm - 1 : -2;
      int32_t by_ins = can_add ? ad - 2 : -2;
      /* The candidate further into the old text, and the deletion when
       * both reach one point — the reference's tie-break, exactly. */
      x = by_del >= by_ins ? by_del : by_ins;
      y = x - k;
      while (x + 1 < n && y + 1 < m && a[a_off + x + 1] == b[b_off + y + 1]) {
        x++;
        y++;
      }
      tr.buf[cur_off + (size_t)j] = x + 2;
      if (x + 1 >= n && y + 1 >= m) {
        depth = d;
        k_final = k;
        tr.len = cur_off + (size_t)d + 1;
        done = 1;
        break;
      }
    }
    if (done) break;
    tr.len = cur_off + (size_t)d + 1;
  }
  if (depth == -1) {
    free(tr.buf);
    return -1;
  }
  /* Backtrack from the first finishing point, applying the same rule at
   * each depth to the stored rows, so the recovered path is the one the
   * search took. */
  int32_t k = k_final;
  x = tr.buf[row_off(depth) + (size_t)((k_final + depth) / 2)] - 2;
  y = x - k;
  int rc = 0;
  for (int32_t d = depth; d >= 1 && rc == 0; d--) {
    size_t prev_off = row_off(d - 1);
    int32_t j = (k + d) / 2;
    int32_t rm = j - 1 >= 0 ? tr.buf[prev_off + (size_t)j - 1] : 0;
    int32_t ad = j < d ? tr.buf[prev_off + (size_t)j] : 0;
    int can_remove = rm != 0 && rm - 1 < n;
    int can_add = ad != 0 && ad - 2 - k < m;
    int32_t by_del = can_remove ? rm - 1 : -2;
    int32_t by_ins = can_add ? ad - 2 : -2;
    if (by_del >= by_ins) {
      /* A deletion of old line rm - 1, then the snake that followed it. */
      rc = runs_push(runs, 0, x - (rm - 2) - 1);
      if (rc == 0) rc = runs_push(runs, 1, 1);
      y = (rm - 2) - (k - 1);
      x = rm - 2;
      k = k - 1;
    } else {
      /* An insertion of new line ad - 2 - k, then the snake that followed. */
      rc = runs_push(runs, 0, x - (ad - 2));
      if (rc == 0) rc = runs_push(runs, 2, 1);
      y = (ad - 2) - (k + 1);
      x = ad - 2;
      k = k + 1;
    }
  }
  /* Depth 0's snake, from before both texts' first lines to where it stopped. */
  if (rc == 0) rc = runs_push(runs, 0, x + 1);
  free(tr.buf);
  if (rc != 0) return -1;
  /* Reverse the collected runs into order. */
  for (int32_t i = 0, j2 = runs->len - 1; i < j2; i++, j2--) {
    uint8_t tk = runs->kind[i];
    runs->kind[i] = runs->kind[j2];
    runs->kind[j2] = tk;
    int32_t tc = runs->count[i];
    runs->count[i] = runs->count[j2];
    runs->count[j2] = tc;
  }
  return 0;
}

/* ------------------------------------------------------------ patch output */

/* Whether this CPU runs AVX2 (checked once, at the first call). */
static int cpu_have_avx2(void) {
  static int cached = -1;
  if (cached != -1) return cached;
  cached = 0;
  unsigned int eax, ebx, ecx, edx;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return 0;
  if (!(ecx & bit_AVX) || !(ecx & bit_OSXSAVE)) return 0;
  unsigned int xcr0_lo, xcr0_hi;
  __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
  if ((xcr0_lo & 0x6) != 0x6) return 0;
  if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return 0;
  if (ebx & bit_AVX2) cached = 1;
  return cached;
}

/* The same search as edit_runs, but the diagonal-max step runs eight
 * diagonals at a time with AVX2 (the snake and the finishing check stay
 * scalar: a snake almost never takes a step). The trace it writes and the
 * path it finds are the scalar version's, exactly — only the max is
 * vectorised, and the value it computes is the same max, so the backtrack
 * (shared with edit_runs) recovers the same script. Falls back to the
 * scalar search when the CPU has no AVX2.
 *
 * When d_est > 0 the search is banded: at depth d only diagonals k with
 * |k - (n - m)| <= d_est - d are tried, because reaching the far corner
 * from k takes at least that many more edits. Returns -3 when the band
 * runs out (d_est was below the true distance); the caller then retries
 * unbanded. d_est = 0 means unbanded. */
__attribute__((target("avx2")))
static int edit_runs_avx2(const int32_t *a, int32_t a_off, int32_t n,
                          const int32_t *b, int32_t b_off, int32_t m,
                          int32_t d_est, Runs *runs) {
  if (n == 0 && m == 0) return 0;
  Trace tr = {NULL, 0, 0};
  if (trace_reserve(&tr, 1) != 0) return -1;
  int32_t x = -1;
  int32_t y = -1;
  while (x + 1 < n && y + 1 < m && a[a_off + x + 1] == b[b_off + y + 1]) {
    x++;
    y++;
  }
  tr.buf[0] = x + 2;
  tr.len = 1;
  if (x + 1 >= n && y + 1 >= m) return 0;
  int32_t depth = -1;
  int32_t k_final = 0;
  const int32_t k_end = n - m;
  const int32_t d_max = d_est > 0 ? d_est : n + m;
  for (int32_t d = 1; d <= d_max; d++) {
    if (d > TRACE_DEPTH_CAP) {
      free(tr.buf);
      return -2;
    }
    if (trace_reserve(&tr, row_off(d) + (size_t)d + 1) != 0) {
      free(tr.buf);
      return -1;
    }
    size_t prev_off = row_off(d - 1);
    size_t cur_off = row_off(d);
    int32_t *prev = tr.buf + prev_off;
    int32_t *cur = tr.buf + cur_off;
    /* The band's j range this row: k = -d + 2j, |k - k_end| <= d_est - d. */
    int32_t j_lo = 0, j_hi = d;
    if (d_est > 0) {
      int32_t rem = d_est - d;
      int32_t klo = k_end - rem;
      int32_t khi = k_end + rem;
      /* j >= ceil((klo + d) / 2), j <= floor((khi + d) / 2). */
      int32_t s_lo = klo + d;
      int32_t s_hi = khi + d;
      int32_t lo = s_lo >= 0 ? (s_lo + 1) / 2 : -((-s_lo) / 2);
      int32_t hi = s_hi >= 0 ? s_hi / 2 : -((-s_hi + 1) / 2);
      if (lo < 0) lo = 0;
      if (hi > d) hi = d;
      j_lo = lo;
      j_hi = hi;
      if (j_lo > j_hi) {
        free(tr.buf);
        return -3;
      }
    }
    /* The vector constants are built fresh each row (a few instructions per
     * row, not per diagonal) so no 32-byte vector ever lives in a named
     * local across the loop: that keeps the compiler from spilling one to
     * the stack, which is what crashed the build that hoisted them. */
    const __m256i vzero = _mm256_setzero_si256();
    const __m256i vone = _mm256_set1_epi32(1);
    const __m256i vtwo = _mm256_set1_epi32(2);
    const __m256i vneg2 = _mm256_set1_epi32(-2);
    const __m256i vn = _mm256_set1_epi32(n);
    const __m256i vm = _mm256_set1_epi32(m);
    const __m256i vkstep = _mm256_set_epi32(14, 12, 10, 8, 6, 4, 2, 0);
    int done = 0;
    /* Diagonal j = 0: only the insertion candidate exists. */
    if (j_lo == 0) {
      int32_t ad = 0 < d ? prev[0] : 0;
      int can_add = ad != 0 && ad - 2 - (-d) < m;
      if (can_add) {
        x = ad - 2;
        y = x - (-d);
        while (x + 1 < n && y + 1 < m && a[a_off + x + 1] == b[b_off + y + 1]) {
          x++;
          y++;
        }
        cur[0] = x + 2;
        if (x + 1 >= n && y + 1 >= m) {
          depth = d;
          k_final = -d;
          tr.len = cur_off + (size_t)d + 1;
          done = 1;
        }
      }
    }
    int32_t j0 = j_lo < 1 ? 1 : j_lo;
    for (; !done && j0 + 7 <= j_hi && j0 <= d - 8; j0 += 8) {
      int32_t k0 = -d + 2 * j0;
      __m256i rm = _mm256_loadu_si256((const __m256i *)(prev + j0 - 1));
      __m256i ad = _mm256_loadu_si256((const __m256i *)(prev + j0));
      __m256i rm1 = _mm256_sub_epi32(rm, vone);
      __m256i can_remove = _mm256_and_si256(
          _mm256_cmpgt_epi32(rm, vzero), _mm256_cmpgt_epi32(vn, rm1));
      __m256i kvec = _mm256_add_epi32(_mm256_set1_epi32(k0), vkstep);
      /* The insertion candidate's VALUE is ad - 2 (its x); the bound
       * ad - 2 - k < m is only its y check. Do not mix the two: using the
       * y value as the candidate reaches far too far. */
      __m256i ad2 = _mm256_sub_epi32(ad, vtwo);
      __m256i ad2k = _mm256_sub_epi32(ad2, kvec);
      __m256i can_add = _mm256_and_si256(
          _mm256_cmpgt_epi32(ad, vzero), _mm256_cmpgt_epi32(vm, ad2k));
      __m256i by_del = _mm256_blendv_epi8(vneg2, rm1, can_remove);
      __m256i by_ins = _mm256_blendv_epi8(vneg2, ad2, can_add);
      __m256i xv = _mm256_max_epi32(by_del, by_ins);
      _mm256_storeu_si256((__m256i *)(cur + j0),
                          _mm256_add_epi32(xv, vtwo));
      for (int t = 0; t < 8 && !done; t++) {
        int32_t j = j0 + t;
        int32_t k = k0 + 2 * t;
        int32_t stored = cur[j];
        if (stored == 0) continue;
        x = stored - 2;
        y = x - k;
        while (x + 1 < n && y + 1 < m && a[a_off + x + 1] == b[b_off + y + 1]) {
          x++;
          y++;
        }
        cur[j] = x + 2;
        if (x + 1 >= n && y + 1 >= m) {
          depth = d;
          k_final = k;
          tr.len = cur_off + (size_t)d + 1;
          done = 1;
        }
      }
    }
    for (int32_t j = done ? j_hi + 1 : j0; j <= j_hi && !done; j++) {
      int32_t k = -d + 2 * j;
      int32_t rm = j - 1 >= 0 ? prev[j - 1] : 0;
      int32_t ad = j < d ? prev[j] : 0;
      int can_remove = rm != 0 && rm - 1 < n;
      int can_add = ad != 0 && ad - 2 - k < m;
      if (!can_remove && !can_add) continue;
      int32_t by_del = can_remove ? rm - 1 : -2;
      int32_t by_ins = can_add ? ad - 2 : -2;
      x = by_del >= by_ins ? by_del : by_ins;
      y = x - k;
      while (x + 1 < n && y + 1 < m && a[a_off + x + 1] == b[b_off + y + 1]) {
        x++;
        y++;
      }
      cur[j] = x + 2;
      if (x + 1 >= n && y + 1 >= m) {
        depth = d;
        k_final = k;
        tr.len = cur_off + (size_t)d + 1;
        done = 1;
      }
    }
    if (done) break;
    tr.len = cur_off + (size_t)d + 1;
  }
  if (depth == -1) {
    free(tr.buf);
    /* Banded and the band ran out: the estimate was below the true
     * distance, so the caller retries unbanded. Unbanded, this cannot
     * happen (the search always reaches both ends by n + m). */
    return d_est > 0 ? -3 : -1;
  }
  /* Backtrack: the same rule on the same stored rows as edit_runs. */
  int32_t k = k_final;
  x = tr.buf[row_off(depth) + (size_t)((k_final + depth) / 2)] - 2;
  y = x - k;
  int rc = 0;
  for (int32_t d = depth; d >= 1 && rc == 0; d--) {
    size_t prev_off = row_off(d - 1);
    int32_t j = (k + d) / 2;
    int32_t rm = j - 1 >= 0 ? tr.buf[prev_off + (size_t)j - 1] : 0;
    int32_t ad = j < d ? tr.buf[prev_off + (size_t)j] : 0;
    int can_remove = rm != 0 && rm - 1 < n;
    int can_add = ad != 0 && ad - 2 - k < m;
    int32_t by_del = can_remove ? rm - 1 : -2;
    int32_t by_ins = can_add ? ad - 2 : -2;
    if (by_del >= by_ins) {
      rc = runs_push(runs, 0, x - (rm - 2) - 1);
      if (rc == 0) rc = runs_push(runs, 1, 1);
      y = (rm - 2) - (k - 1);
      x = rm - 2;
      k = k - 1;
    } else {
      rc = runs_push(runs, 0, x - (ad - 2));
      if (rc == 0) rc = runs_push(runs, 2, 1);
      y = (ad - 2) - (k + 1);
      x = ad - 2;
      k = k + 1;
    }
  }
  if (rc == 0) rc = runs_push(runs, 0, x + 1);
  free(tr.buf);
  if (rc != 0) return -1;
  for (int32_t i = 0, j2 = runs->len - 1; i < j2; i++, j2--) {
    uint8_t tk = runs->kind[i];
    runs->kind[i] = runs->kind[j2];
    runs->kind[j2] = tk;
    int32_t tc = runs->count[i];
    runs->count[i] = runs->count[j2];
    runs->count[j2] = tc;
  }
  return 0;
}

typedef struct {
  uint16_t *p;
  size_t len;
  size_t cap;
} Out;

static int out_reserve(Out *o, size_t need) {
  if (o->len + need <= o->cap) return 0;
  size_t ncap = o->cap ? o->cap : 65536;
  while (ncap < o->len + need) ncap *= 2;
  uint16_t *np = (uint16_t *)realloc(o->p, ncap * sizeof(uint16_t));
  if (!np) return -1;
  o->p = np;
  o->cap = ncap;
  return 0;
}

static int out_u16(Out *o, uint16_t c) {
  if (out_reserve(o, 1) != 0) return -1;
  o->p[o->len++] = c;
  return 0;
}

static int out_mem(Out *o, const uint16_t *p, size_t n) {
  if (out_reserve(o, n) != 0) return -1;
  memcpy(o->p + o->len, p, n * sizeof(uint16_t));
  o->len += n;
  return 0;
}

static int out_ascii(Out *o, const char *s) {
  size_t n = strlen(s);
  if (out_reserve(o, n) != 0) return -1;
  for (size_t i = 0; i < n; i++) o->p[o->len++] = (uint16_t)(unsigned char)s[i];
  return 0;
}

static int out_int(Out *o, int32_t v) {
  char buf[16];
  int n = 0;
  int neg = v < 0;
  uint32_t u = neg ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
  char rev[16];
  int r = 0;
  do {
    rev[r++] = (char)('0' + (u % 10));
    u /= 10;
  } while (u);
  if (neg) buf[n++] = '-';
  while (r > 0) buf[n++] = rev[--r];
  if (out_reserve(o, (size_t)n) != 0) return -1;
  for (int i = 0; i < n; i++) o->p[o->len++] = (uint16_t)(unsigned char)buf[i];
  return 0;
}

/* A line as the patch writes it: its op, the line, a newline, and "%" on a
 * line of its own when it had none. */
static int out_written(Out *o, uint16_t op, const Line *line) {
  if (out_u16(o, op) != 0) return -1;
  if (out_mem(o, line->p, (size_t)line->len) != 0) return -1;
  if (!line->has_nl) {
    if (out_ascii(o, "\n%\n") != 0) return -1;
  }
  return 0;
}

/* ------------------------------------------------------------------- diff */

/* The patch of old into new, as a fresh UTF-16 buffer (*out_units long), or
 * NULL on failure. Falls back to the caller when *too_big is set (the edit
 * distance passed the trace cap). */
static uint16_t *diff_patch(const uint16_t *old_text, int32_t old_units,
                            const uint16_t *new_text, int32_t new_units,
                            int32_t *out_units, int *too_big) {
  *too_big = 0;
  Line *a = NULL;
  Line *b = NULL;
  int32_t n = tokenize(old_text, old_units, &a);
  int32_t m = tokenize(new_text, new_units, &b);
  if (n < 0 || m < 0) {
    free(a);
    free(b);
    return NULL;
  }
  Intern t;
  if (intern_init(&t, 65536) != 0) {
    free(a);
    free(b);
    return NULL;
  }
  int32_t *a_ids = (int32_t *)malloc((n > 0 ? (size_t)n : 1) * sizeof(int32_t));
  int32_t *b_ids = (int32_t *)malloc((m > 0 ? (size_t)m : 1) * sizeof(int32_t));
  if (!a_ids || !b_ids) {
    free(a_ids);
    free(b_ids);
    intern_free(&t);
    free(a);
    free(b);
    return NULL;
  }
  int fail = 0;
  for (int32_t i = 0; i < n && !fail; i++) {
    int32_t id = intern_get(&t, a[i].p, a[i].len);
    if (id < 0) fail = 1;
    else a_ids[i] = id;
  }
  for (int32_t i = 0; i < m && !fail; i++) {
    int32_t id = intern_get(&t, b[i].p, b[i].len);
    if (id < 0) fail = 1;
    else b_ids[i] = id;
  }
  if (fail) {
    free(a_ids);
    free(b_ids);
    intern_free(&t);
    free(a);
    free(b);
    return NULL;
  }
  /* The common prefix, then the common suffix of what is left. */
  int32_t prefix = 0;
  while (prefix < n && prefix < m && a_ids[prefix] == b_ids[prefix]) prefix++;
  int32_t suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix &&
         a_ids[n - 1 - suffix] == b_ids[m - 1 - suffix])
    suffix++;
  /* The runs: the kept prefix, the middle script, the kept suffix. */
  int32_t runs_cap = 8192;
  int32_t *run_kind = (int32_t *)malloc((size_t)runs_cap * sizeof(int32_t));
  int32_t *run_count = (int32_t *)malloc((size_t)runs_cap * sizeof(int32_t));
  int32_t runs_len = 0;
  if (!run_kind || !run_count) fail = 1;
  if (!fail && prefix > 0) {
    run_kind[runs_len] = 0;
    run_count[runs_len] = prefix;
    runs_len++;
  }
  Runs mid = {NULL, NULL, 0, 0};
  int erc = 0;
  if (!fail) {
    /* AVX2 when the CPU has it (and MAKEFUN_DIFF_FORCE_SCALAR is unset);
     * the scalar search otherwise. Both write the same trace and recover
     * the same script. */
    int use_avx2 = cpu_have_avx2() && getenv("MAKEFUN_DIFF_FORCE_SCALAR") == NULL;
    int32_t mid_n = n - prefix - suffix;
    int32_t mid_m = m - prefix - suffix;
    /* A lower bound on the middle distance, from the line multisets: each
     * edit moves one line's count by one, so the summed absolute count
     * difference cannot exceed the distance. */
    int32_t d_est = 0;
    if (use_avx2 && mid_n > 0 && mid_m > 0) {
      int32_t n_ids = t.next_id;
      int32_t *co = (int32_t *)calloc((size_t)n_ids, sizeof(int32_t));
      int32_t *cn = (int32_t *)calloc((size_t)n_ids, sizeof(int32_t));
      if (co && cn) {
        for (int32_t i = 0; i < mid_n; i++) co[a_ids[prefix + i]]++;
        for (int32_t i = 0; i < mid_m; i++) cn[b_ids[prefix + i]]++;
        int64_t lb = 0;
        for (int32_t i = 0; i < n_ids; i++) {
          int32_t dd = co[i] - cn[i];
          lb += dd < 0 ? -(int64_t)dd : (int64_t)dd;
        }
        /* The distance runs about 1.7x this bound on the practice cases;
         * twice the bound plus slack is a safe band, and a miss only costs
         * a retry, never a wrong answer. */
        int64_t est = lb * 2 + 256;
        d_est = est > INT32_MAX ? INT32_MAX : (int32_t)est;
      }
      free(co);
      free(cn);
    }
    if (use_avx2) {
      erc = edit_runs_avx2(a_ids, prefix, mid_n, b_ids, prefix, mid_m,
                           d_est, &mid);
      if (erc == -3) {
        /* The band ran out: the estimate was below the true distance.
         * Retry unbanded (same AVX2 search, no band). */
        erc = edit_runs_avx2(a_ids, prefix, mid_n, b_ids, prefix, mid_m,
                             0, &mid);
      }
    } else {
      erc = edit_runs(a_ids, prefix, mid_n, b_ids, prefix, mid_m, &mid);
    }
    if (erc == -2) {
      *too_big = 1;
      fail = 1;
    } else if (erc != 0) {
      fail = 1;
    }
  }
  if (!fail) {
    for (int32_t i = 0; i < mid.len; i++) {
      if (runs_len == runs_cap) {
        runs_cap *= 2;
        int32_t *nk = (int32_t *)realloc(run_kind, (size_t)runs_cap * sizeof(int32_t));
        int32_t *nc = (int32_t *)realloc(run_count, (size_t)runs_cap * sizeof(int32_t));
        if (!nk || !nc) { fail = 1; break; }
        run_kind = nk;
        run_count = nc;
      }
      run_kind[runs_len] = mid.kind[i];
      run_count[runs_len] = mid.count[i];
      runs_len++;
    }
  }
  free(mid.kind);
  free(mid.count);
  if (!fail && suffix > 0) {
    if (runs_len == runs_cap) {
      runs_cap *= 2;
      int32_t *nk = (int32_t *)realloc(run_kind, (size_t)runs_cap * sizeof(int32_t));
      int32_t *nc = (int32_t *)realloc(run_count, (size_t)runs_cap * sizeof(int32_t));
      if (!nk || !nc) fail = 1;
      else { run_kind = nk; run_count = nc; }
    }
    if (!fail) {
      run_kind[runs_len] = 0;
      run_count[runs_len] = suffix;
      runs_len++;
    }
  }
  if (fail) {
    free(run_kind);
    free(run_count);
    free(a_ids);
    free(b_ids);
    intern_free(&t);
    free(a);
    free(b);
    return NULL;
  }
  /* The change runs: each a stretch of deletions and insertions between two
   * kept lines, at old line o and new line p. */
  typedef struct { int32_t o, p, dels, ins; } Change;
  Change *changes = (Change *)malloc((size_t)(runs_len + 1) * sizeof(Change));
  if (!changes) {
    free(run_kind);
    free(run_count);
    free(a_ids);
    free(b_ids);
    intern_free(&t);
    free(a);
    free(b);
    return NULL;
  }
  int32_t changes_len = 0;
  int32_t o = 0, p = 0, deleted = 0, inserted = 0;
  for (int32_t i = 0; i < runs_len; i++) {
    int32_t kind = run_kind[i];
    int32_t count = run_count[i];
    if (kind == 0) {
      o += count;
      p += count;
      continue;
    }
    Change *c = changes_len > 0 ? &changes[changes_len - 1] : NULL;
    if (c == NULL || c->o + c->dels != o || c->p + c->ins != p) {
      c = &changes[changes_len++];
      c->o = o;
      c->p = p;
      c->dels = 0;
      c->ins = 0;
    }
    if (kind == 1) {
      c->dels += count;
      o += count;
      deleted += count;
    } else {
      c->ins += count;
      p += count;
      inserted += count;
    }
  }
  free(run_kind);
  free(run_count);
  /* The hunks: change runs at most 2 * 3 kept lines apart share one. */
  typedef struct { int32_t first, last; } Hunk; /* indices into changes */
  Hunk *hunks = (Hunk *)malloc((size_t)(changes_len + 1) * sizeof(Hunk));
  if (!hunks) {
    free(changes);
    free(a_ids);
    free(b_ids);
    intern_free(&t);
    free(a);
    free(b);
    return NULL;
  }
  int32_t hunks_len = 0;
  for (int32_t i = 0; i < changes_len; i++) {
    if (hunks_len > 0) {
      Change *prev = &changes[hunks[hunks_len - 1].last];
      if (changes[i].o - (prev->o + prev->dels) <= 2 * 3) {
        hunks[hunks_len - 1].last = i;
        continue;
      }
    }
    hunks[hunks_len].first = i;
    hunks[hunks_len].last = i;
    hunks_len++;
  }
  Out out = {NULL, 0, 0};
  int ok = out_ascii(&out, "makefun-diff/1 old=") == 0 &&
           out_int(&out, n) == 0 && out_ascii(&out, " new=") == 0 &&
           out_int(&out, m) == 0 && out_ascii(&out, " hunks=") == 0 &&
           out_int(&out, hunks_len) == 0 && out_ascii(&out, " deleted=") == 0 &&
           out_int(&out, deleted) == 0 && out_ascii(&out, " inserted=") == 0 &&
           out_int(&out, inserted) == 0 && out_ascii(&out, "\n") == 0;
  for (int32_t hi = 0; hi < hunks_len && ok; hi++) {
    Change *first = &changes[hunks[hi].first];
    Change *last = &changes[hunks[hi].last];
    int32_t old_start = first->o - 3 > 0 ? first->o - 3 : 0;
    int32_t new_start = first->p - (first->o - old_start);
    int32_t after = n - (last->o + last->dels);
    if (after > 3) after = 3;
    int32_t old_end = last->o + last->dels + after;
    int32_t new_end = last->p + last->ins + after;
    ok = out_ascii(&out, "@ ") == 0 && out_int(&out, old_start + 1) == 0 &&
         out_ascii(&out, " ") == 0 && out_int(&out, old_end - old_start) == 0 &&
         out_ascii(&out, " ") == 0 && out_int(&out, new_start + 1) == 0 &&
         out_ascii(&out, " ") == 0 && out_int(&out, new_end - new_start) == 0 &&
         out_ascii(&out, "\n") == 0;
    int32_t at = old_start;
    for (int32_t ci = hunks[hi].first; ci <= hunks[hi].last && ok; ci++) {
      Change *c = &changes[ci];
      for (; at < c->o && ok; at++)
        ok = out_written(&out, (uint16_t)'=', &a[at]) == 0;
      for (int32_t k2 = 0; k2 < c->dels && ok; k2++)
        ok = out_written(&out, (uint16_t)'-', &a[c->o + k2]) == 0;
      for (int32_t k2 = 0; k2 < c->ins && ok; k2++)
        ok = out_written(&out, (uint16_t)'+', &b[c->p + k2]) == 0;
      at = c->o + c->dels;
    }
    for (; at < old_end && ok; at++)
      ok = out_written(&out, (uint16_t)'=', &a[at]) == 0;
  }
  free(hunks);
  free(changes);
  free(a_ids);
  free(b_ids);
  intern_free(&t);
  free(a);
  free(b);
  if (!ok) {
    free(out.p);
    return NULL;
  }
  *out_units = (int32_t)out.len;
  return out.p;
}

/* -------------------------------------------------------------- N-API glue */

static napi_value diff_run(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok ||
      argc < 1) {
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  napi_value input = argv[0];
  napi_valuetype t;
  if (napi_typeof(env, input, &t) != napi_ok || t != napi_object) {
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  napi_value old_v, new_v;
  if (napi_get_named_property(env, input, "old", &old_v) != napi_ok ||
      napi_get_named_property(env, input, "new", &new_v) != napi_ok) {
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  napi_valuetype to, tn;
  if (napi_typeof(env, old_v, &to) != napi_ok || to != napi_string ||
      napi_typeof(env, new_v, &tn) != napi_ok || tn != napi_string) {
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  size_t old_len = 0, new_len = 0;
  if (napi_get_value_string_utf16(env, old_v, NULL, 0, &old_len) != napi_ok ||
      napi_get_value_string_utf16(env, new_v, NULL, 0, &new_len) != napi_ok) {
    napi_throw_error(env, NULL, "makefun-diff: could not read the input strings");
    return NULL;
  }
  uint16_t *old_buf = (uint16_t *)malloc((old_len + 1) * sizeof(uint16_t));
  uint16_t *new_buf = (uint16_t *)malloc((new_len + 1) * sizeof(uint16_t));
  if (!old_buf || !new_buf) {
    free(old_buf);
    free(new_buf);
    napi_throw_error(env, NULL, "makefun-diff: out of memory");
    return NULL;
  }
  if (napi_get_value_string_utf16(env, old_v, old_buf, old_len + 1, &old_len) != napi_ok ||
      napi_get_value_string_utf16(env, new_v, new_buf, new_len + 1, &new_len) != napi_ok) {
    free(old_buf);
    free(new_buf);
    napi_throw_error(env, NULL, "makefun-diff: could not read the input strings");
    return NULL;
  }
  int too_big = 0;
  int32_t out_len = 0;
  uint16_t *out = diff_patch(old_buf, (int32_t)old_len, new_buf,
                             (int32_t)new_len, &out_len, &too_big);
  free(old_buf);
  free(new_buf);
  if (!out) {
    if (too_big) {
      napi_value code, msg, err_obj;
      napi_create_string_utf8(env, "MAKEFUN_DIFF_TOO_BIG", NAPI_AUTO_LENGTH, &code);
      napi_create_string_utf8(env, "makefun-diff: edit distance exceeds the native trace cap", NAPI_AUTO_LENGTH, &msg);
      napi_create_error(env, code, msg, &err_obj);
      napi_throw(env, err_obj);
    } else {
      napi_throw_error(env, NULL, "makefun-diff: out of memory");
    }
    return NULL;
  }
  napi_value result;
  napi_status st = napi_create_string_utf16(env, out, (size_t)out_len, &result);
  free(out);
  if (st != napi_ok) {
    napi_throw_error(env, NULL, "makefun-diff: could not return the patch");
    return NULL;
  }
  return result;
}

NAPI_MODULE_INIT() {
  napi_value fn;
  if (napi_create_function(env, "run", NAPI_AUTO_LENGTH, diff_run, NULL, &fn) != napi_ok)
    return NULL;
  if (napi_set_named_property(env, exports, "run", fn) != napi_ok)
    return NULL;
  return exports;
}
