#include "ast_serde.h"
#include "ast_visitor.h"
#include "hashmap.h"
#include "hashutils.h"
#include "ptrmap.h"
#include <stdio.h>
#include <string.h>
#ifdef ENABLE_AST_COMPRESSION
#include <zstd.h>
#endif

typedef struct {
  uint8_t *data;
  size_t size;
  size_t cap;
} ByteBuffer;

bool buf_append(ByteBuffer *buf, const void *data, size_t len) {
  if (len == 0)
    return true;
  if (buf->size + len > buf->cap) {
    size_t new_cap = (buf->cap == 0) ? 4096 : buf->cap;
    while (buf->size + len > new_cap)
      new_cap *= 2;
    uint8_t *new_data = realloc(buf->data, new_cap);
    if (!new_data) {
      fprintf(stderr,
              "Serialization Error: Out of memory writing to ByteBuffer.\n");
      return false;
    }
    buf->data = new_data;
    buf->cap = new_cap;
  }
  memcpy(buf->data + buf->size, data, len);
  buf->size += len;
  return true;
}

static inline DataType *get_node_datatype(AstNode *n) {
  if (!n)
    return NULL;
  switch (n->type) {
  case AST_VAR_DECL:
    return &n->as.var_decl.type;
  case AST_FUNC:
    return &n->as.func_def.ret_type;
  case AST_PARAM:
    return &n->as.fn_param.type;
  case AST_CAST:
    return &n->as.cast.target;
  case AST_SIZEOF:
    return &n->as.sizeof_expr.target_type;
  default:
    return NULL;
  }
}

typedef struct {
  AstNode **queue;
  uint32_t q_cap;
  uint32_t tail;
  PtrMap *map;
} GatherCtx;

// Gathers nodes in DFS order
VisitResult gather_enter(AstVisitor *visitor, AstNode *n) {
  GatherCtx *ctx = (GatherCtx *)visitor->user_data;
  // Add to map, preventing duplicates
  if (!ptrmap_put(ctx->map, n, ctx->tail)) {
    return VISIT_CONTINUE;
  }
  if (ctx->tail >= ctx->q_cap) {
    uint32_t new_cap = ctx->q_cap * 2;
    AstNode **new_queue =
        realloc(ctx->queue, (size_t)new_cap * sizeof(AstNode *));
    if (!new_queue) {
      if (visitor->panic_env)
        longjmp(*visitor->panic_env, 1);
      return VISIT_ABORT;
    }
    ctx->queue = new_queue;
    ctx->q_cap = new_cap;
  }
  ctx->queue[ctx->tail++] = n;

  // Traverse dim_sizes manually since ast_traverse doesnt natively follow them
  if (n->eval_type.array_dimens > 0 && n->eval_type.dim_sizes) {
    for (uint32_t d = 0; d < n->eval_type.array_dimens; d++) {
      if (n->eval_type.dim_sizes[d])
        ast_traverse(visitor, n->eval_type.dim_sizes[d]);
    }
  }
  DataType *dt2 = get_node_datatype(n);
  if (dt2 && dt2->array_dimens > 0 && dt2->dim_sizes) {
    for (uint32_t d = 0; d < dt2->array_dimens; d++) {
      if (dt2->dim_sizes[d])
        ast_traverse(visitor, dt2->dim_sizes[d]);
    }
  }
  return VISIT_CONTINUE;
}

// Kept in its own frame so locals of the caller are not clobbered by longjmp
static bool gather_nodes(AstNode *root, GatherCtx *ctx) {
  AstVisitor visitor = {0};
  visitor.user_data = ctx;
  visitor.enter_node = gather_enter;
  jmp_buf panic_env;
  visitor.panic_env = &panic_env;
  if (setjmp(panic_env) != 0)
    return false;
  ast_traverse(&visitor, root);
  return true;
}

#define TAG_MASK 0xFFF0000000000000ULL
#define TAG_AST 0xA570000000000000ULL
#define TAG_TOK 0x70B0000000000000ULL
#define TAG_KWD 0x5DD0000000000000ULL
#define TAG_NUL 0x1D10000000000000ULL
#define TAG_STR 0x57B0000000000000ULL // index into the serialized string table

#define CACHE_MAGIC_RAW 0x554E4341u
#define CACHE_MAGIC_ZSTD 0x5A4D4341u

typedef struct {
  const char *ptr;
  uint32_t len;
  uint32_t idx;
} StrTabEntry;

typedef struct {
  StrTabEntry *entries;
  size_t cap;
  uint32_t count;
  ByteBuffer *buf;
} StrTab;

static inline uint64_t strtab_hash(const char *p, uint32_t len) {
  uint64_t h = 1469598103934665603ULL;
  h ^= (uint64_t)(uintptr_t)p;
  h *= 1099511628211ULL;
  h ^= (uint64_t)len;
  h *= 1099511628211ULL;
  return h;
}

static bool strtab_init(StrTab *st, ByteBuffer *buf) {
  st->cap = 1024;
  st->count = 0;
  st->buf = buf;
  st->entries = calloc(st->cap, sizeof(StrTabEntry));
  return st->entries != NULL;
}

static bool strtab_grow(StrTab *st) {
  size_t new_cap = st->cap * 2;
  StrTabEntry *ne = calloc(new_cap, sizeof(StrTabEntry));
  if (!ne)
    return false;
  size_t mask = new_cap - 1;
  for (size_t i = 0; i < st->cap; i++) {
    StrTabEntry e = st->entries[i];
    if (!e.ptr)
      continue;
    size_t slot = (size_t)(strtab_hash(e.ptr, e.len) & mask);
    while (ne[slot].ptr)
      slot = (slot + 1) & mask;
    ne[slot] = e;
  }
  free(st->entries);
  st->entries = ne;
  st->cap = new_cap;
  return true;
}

static uint32_t strtab_intern(StrTab *st, const char *s, uint32_t len) {
  if ((st->count + 1) * 10 >= st->cap * 7) {
    if (!strtab_grow(st))
      return UINT32_MAX;
  }
  size_t mask = st->cap - 1;
  size_t slot = (size_t)(strtab_hash(s, len) & mask);
  while (st->entries[slot].ptr) {
    if (st->entries[slot].ptr == s && st->entries[slot].len == len)
      return st->entries[slot].idx;
    slot = (slot + 1) & mask;
  }
  uint32_t idx = st->count;
  if (!buf_append(st->buf, &len, sizeof(uint32_t)))
    return UINT32_MAX;
  if (!buf_append(st->buf, s, len))
    return UINT32_MAX;
  st->entries[slot].ptr = s;
  st->entries[slot].len = len;
  st->entries[slot].idx = idx;
  st->count++;
  return idx;
}

// Copy out any token string that is NOT backed by this modules source
static bool tag_token(Token *t, StrTab *st, const char *source_base,
                      size_t source_len) {
  const char *s = t->start;
  if (!s || t->len == 0 || t->len > (1u << 24))
    return true;
  if (source_base && s >= source_base && s <= source_base + source_len)
    return true; // handled by TAG_TOK in the raw scan
  for (size_t k = 0; k < typelistlen; k++)
    if (s == typelist[k])
      return true; // handled by TAG_KWD
  uint32_t idx = strtab_intern(st, s, t->len);
  if (idx == UINT32_MAX)
    return false;
  t->start = (const char *)(uintptr_t)(TAG_STR | (uint64_t)idx);
  return true;
}

// NOTE: if adding a new Token field to AstNode, add it here too
static bool tag_node_strings(AstNode *n, StrTab *st, const char *source_base,
                             size_t source_len) {
  Token *toks[8];
  size_t c = 0;
  toks[c++] = &n->eval_type.name;
  DataType *dt = get_node_datatype(n);
  if (dt)
    toks[c++] = &dt->name;

  switch (n->type) {
  case AST_FUNC:
    toks[c++] = &n->as.func_def.fn_name;
    break;
  case AST_PARAM:
    toks[c++] = &n->as.fn_param.id;
    break;
  case AST_VAR_DECL:
    toks[c++] = &n->as.var_decl.id;
    break;
  case AST_BINOP:
    toks[c++] = &n->as.binop.op;
    break;
  case AST_UOP:
  case AST_ADDR_OF:
  case AST_DEREF:
    toks[c++] = &n->as.unop.op;
    break;
  case AST_IDENTIF:
    toks[c++] = &n->as.identif.val;
    break;
  case AST_NUM_LIT:
    toks[c++] = &n->as.num_lit.val;
    break;
  case AST_CHAR_LIT:
    toks[c++] = &n->as.char_lit.val;
    break;
  case AST_STR_LIT:
    toks[c++] = &n->as.str_lit.val;
    break;
  case AST_BOOL_LIT:
    toks[c++] = &n->as.bool_lit.val;
    break;
  case AST_MEMBER:
    toks[c++] = &n->as.member.name;
    toks[c++] = &n->as.member.type;
    break;
  case AST_STRUCT:
    toks[c++] = &n->as.struct_def.structn;
    break;
  case AST_UNION:
    toks[c++] = &n->as.union_def.unionn;
    break;
  case AST_ENUM:
    toks[c++] = &n->as.enum_def.enumn;
    break;
  case AST_ENUM_MEMBER:
    toks[c++] = &n->as.enum_member.name;
    break;
  case AST_USE:
    toks[c++] = &n->as.use_stmt.path;
    toks[c++] = &n->as.use_stmt.alias;
    break;
  default:
    break;
  }
  for (size_t i = 0; i < c; i++)
    if (!tag_token(toks[i], st, source_base, source_len))
      return false;
  return true;
}

void cache_write_ast(const char *cache_path, AstNode *root,
                     const char *source_base, uint64_t content_hash) {
  if (!root)
    return;

  PtrMap map;
  ptrmap_init(&map, 2048);

  GatherCtx ctx = {0};
  ctx.q_cap = 1024;
  ctx.queue = malloc((size_t)ctx.q_cap * sizeof(AstNode *));
  ctx.map = &map;
  if (!ctx.queue) {
    free(map.entries);
    return;
  }
  if (!gather_nodes(root, &ctx)) {
    fprintf(stderr, "OOM encountered during cache write gathering\n");
    free(ctx.queue);
    free(map.entries);
    return;
  }

  ByteBuffer node_buf = {0};
  ByteBuffer str_buf = {0};
  ByteBuffer out_buf = {0};
  StrTab st = {0};
  bool ok = strtab_init(&st, &str_buf);

  uint32_t node_count = ctx.tail;
  size_t source_len = source_base ? strlen(source_base) : 0;

  for (uint32_t i = 0; ok && i < node_count; i++) {
    AstNode flat = *ctx.queue[i];

    // Save every string that the raw scan below would destroy
    if (!tag_node_strings(&flat, &st, source_base, source_len)) {
      ok = false;
      break;
    }

    // Isolate dynamic array sizes (written as index lists after the node)
    AstNode **dim1 = flat.eval_type.dim_sizes;
    uint32_t len1 = flat.eval_type.array_dimens;
    flat.eval_type.dim_sizes = NULL;
    AstNode **dim2 = NULL;
    uint32_t len2 = 0;
    DataType *dt2 = get_node_datatype(&flat);
    if (dt2) {
      dim2 = dt2->dim_sizes;
      len2 = dt2->array_dimens;
      dt2->dim_sizes = NULL;
    }

    // res_sm is a runtime only symbol pointer, never a string
    size_t skip_slot = SIZE_MAX;
    if (flat.type == AST_IDENTIF)
      skip_slot = (size_t)((char *)&flat.as.identif.res_sm - (char *)&flat) /
                  sizeof(void *);

    // Tagged pointer scan
    void **ptrs = (void **)&flat;
    size_t num_ptrs = sizeof(AstNode) / sizeof(void *);
    for (size_t p = 0; p < num_ptrs; p++) {
      void *val = ptrs[p];
      if (!val)
        continue;
      uint64_t raw = (uint64_t)(uintptr_t)val;
      uint64_t tag = raw & TAG_MASK;
      if (tag == TAG_AST || tag == TAG_TOK || tag == TAG_KWD ||
          tag == TAG_NUL || tag == TAG_STR)
        continue; // already encoded, do not clobber

      uint32_t idx = ptrmap_get(&map, val);
      if (idx != UINT32_MAX) {
        ptrs[p] = (void *)(uintptr_t)(TAG_AST | (uint64_t)idx);
        continue;
      }
      if (source_base && (const char *)val >= source_base &&
          (const char *)val <= source_base + source_len) {
        uint32_t offset = (uint32_t)((const char *)val - source_base);
        ptrs[p] = (void *)(uintptr_t)(TAG_TOK | (uint64_t)offset);
        continue;
      }
      bool is_kw = false;
      for (size_t k = 0; k < typelistlen; k++) {
        if ((const char *)val == typelist[k]) {
          ptrs[p] = (void *)(uintptr_t)(TAG_KWD | (uint64_t)k);
          is_kw = true;
          break;
        }
      }
      if (is_kw)
        continue;

      // A leftover pointer followed by a plausible Token
      // header is a string field we forgot to enumerate. Save it.
      if (p != skip_slot && p + 2 < num_ptrs &&
          (uintptr_t)val > 0x000000FFFFFFFFFFULL) {
        uint64_t hdr = (uint64_t)(uintptr_t)ptrs[p + 1];
        uint64_t loc = (uint64_t)(uintptr_t)ptrs[p + 2];
        uint32_t slen = (uint32_t)(hdr & 0xFFFFFFFFu);
        uint32_t stype = (uint32_t)(hdr >> 32);
        uint32_t line = (uint32_t)(loc & 0xFFFFFFFFu);
        uint32_t col = (uint32_t)(loc >> 32);
        if (slen > 0 && slen <= 65536 && stype < 512 && line < (1u << 24) &&
            col < (1u << 24)) {
          uint32_t sidx = strtab_intern(&st, (const char *)val, slen);
          if (sidx == UINT32_MAX) {
            ok = false;
            break;
          }
          ptrs[p] = (void *)(uintptr_t)(TAG_STR | (uint64_t)sidx);
          continue;
        }
      }

      // Runtime only ptr. Rebuilt later
      if ((uintptr_t)val > 0x000000FFFFFFFFFFULL)
        ptrs[p] = (void *)(uintptr_t)TAG_NUL;
    }

    if (!ok)
      break;
    if (!buf_append(&node_buf, &flat, sizeof(AstNode))) {
      ok = false;
      break;
    }
    for (uint32_t d = 0; ok && d < len1; d++) {
      uint32_t idx = (dim1 && dim1[d]) ? ptrmap_get(&map, dim1[d]) : UINT32_MAX;
      if (!buf_append(&node_buf, &idx, sizeof(uint32_t)))
        ok = false;
    }
    for (uint32_t d = 0; ok && d < len2; d++) {
      uint32_t idx = (dim2 && dim2[d]) ? ptrmap_get(&map, dim2[d]) : UINT32_MAX;
      if (!buf_append(&node_buf, &idx, sizeof(uint32_t)))
        ok = false;
    }
  }

  if (ok) {
    uint32_t str_count = st.count;
    ok = buf_append(&out_buf, &node_count, sizeof(uint32_t)) &&
         buf_append(&out_buf, &str_count, sizeof(uint32_t)) &&
         buf_append(&out_buf, str_buf.data, str_buf.size) &&
         buf_append(&out_buf, node_buf.data, node_buf.size);
  }

  free(st.entries);
  free(str_buf.data);
  free(node_buf.data);
  free(ctx.queue);
  free(map.entries);

  if (!ok) {
    fprintf(stderr, "Serialization Error: could not build AST cache image.\n");
    free(out_buf.data);
    return;
  }

  FILE *fp = fopen(cache_path, "wb");
  if (!fp) {
    free(out_buf.data);
    return;
  }
  fwrite(&content_hash, sizeof(uint64_t), 1, fp);
  bool wrote = false;
#ifdef ENABLE_AST_COMPRESSION
  size_t cBuffSize = ZSTD_compressBound(out_buf.size);
  void *cBuff = malloc(cBuffSize);
  if (cBuff) {
    size_t cSize =
        ZSTD_compress(cBuff, cBuffSize, out_buf.data, out_buf.size, 1);
    if (!ZSTD_isError(cSize)) {
      uint32_t magic = CACHE_MAGIC_ZSTD;
      uint64_t uncomp_size = out_buf.size;
      fwrite(&magic, sizeof(uint32_t), 1, fp);
      fwrite(&uncomp_size, sizeof(uint64_t), 1, fp);
      fwrite(cBuff, 1, cSize, fp);
      wrote = true;
    } else {
      fprintf(stderr, "ZSTD Compression failed, falling back to raw.\n");
    }
    free(cBuff);
  }
#endif
  if (!wrote) {
    uint32_t magic = CACHE_MAGIC_RAW;
    fwrite(&magic, sizeof(uint32_t), 1, fp);
    fwrite(out_buf.data, 1, out_buf.size, fp);
  }
  fclose(fp);
  free(out_buf.data);
}

static inline bool read_mem(void *dest, size_t size, const void *buffer,
                            size_t buf_size, size_t *offset) {
  if (size > buf_size || *offset > buf_size - size) {
    fprintf(stderr,
            "Cache read: buffer over-read at offset %zu, size %zu, "
            "buffer size %zu\n",
            *offset, size, buf_size);
    return false;
  }
  memcpy(dest, (const char *)buffer + *offset, size);
  *offset += size;
  return true;
}

AstNode *cache_read_ast(Arena *arena, const char *cache_path,
                        const char *source_base, size_t skip_bytes) {
  FILE *fp = NULL;
  void *read_buffer = NULL;
  void *comp_buf = NULL;
  size_t buf_size = 0, read_offset = 0;
  size_t source_len = source_base ? strlen(source_base) : 0;
  uint32_t magic = 0, node_count = 0, str_count = 0;
  char **strings = NULL;
  AstNode *nodes = NULL;
  long data_start = 0, file_end = 0;

  fp = fopen(cache_path, "rb");
  if (!fp)
    return NULL;
  if (skip_bytes > 0 && fseek(fp, (long)skip_bytes, SEEK_SET) != 0)
    goto fail;
  if (fread(&magic, sizeof(uint32_t), 1, fp) != 1)
    goto fail;
  if (magic != CACHE_MAGIC_RAW && magic != CACHE_MAGIC_ZSTD) {
    fprintf(stderr, "Error reading ast: invalid magic 0x%08X\n", magic);
    goto fail;
  }

  if (magic == CACHE_MAGIC_ZSTD) {
#ifdef ENABLE_AST_COMPRESSION
    uint64_t uncomp_size = 0;
    size_t comp_size = 0;
    if (fread(&uncomp_size, sizeof(uint64_t), 1, fp) != 1)
      goto fail;
    if (uncomp_size == 0 || uncomp_size > (1ULL << 32))
      goto fail;
    data_start = ftell(fp);
    if (data_start < 0)
      goto fail;
    if (fseek(fp, 0, SEEK_END) != 0)
      goto fail;
    file_end = ftell(fp);
    if (file_end < data_start)
      goto fail;
    comp_size = (size_t)(file_end - data_start);
    if (fseek(fp, data_start, SEEK_SET) != 0)
      goto fail;
    comp_buf = malloc(comp_size ? comp_size : 1);
    if (!comp_buf)
      goto fail;
    if (fread(comp_buf, 1, comp_size, fp) != comp_size)
      goto fail;
    fclose(fp);
    fp = NULL;
    buf_size = (size_t)uncomp_size;
    read_buffer = malloc(buf_size);
    if (!read_buffer)
      goto fail;
    size_t dSize = ZSTD_decompress(read_buffer, buf_size, comp_buf, comp_size);
    free(comp_buf);
    comp_buf = NULL;
    if (ZSTD_isError(dSize) || dSize != buf_size)
      goto fail;
#else
    fprintf(stderr,
            "Error: Cache is compressed but ENABLE_AST_COMPRESSION is off.\n");
    goto fail;
#endif
  } else {
    data_start = ftell(fp);
    if (data_start < 0)
      goto fail;
    if (fseek(fp, 0, SEEK_END) != 0)
      goto fail;
    file_end = ftell(fp);
    if (file_end < data_start)
      goto fail;
    buf_size = (size_t)(file_end - data_start);
    if (fseek(fp, data_start, SEEK_SET) != 0)
      goto fail;
    read_buffer = malloc(buf_size ? buf_size : 1);
    if (!read_buffer)
      goto fail;
    if (fread(read_buffer, 1, buf_size, fp) != buf_size)
      goto fail;
    fclose(fp);
    fp = NULL;
  }

  if (!read_mem(&node_count, sizeof(uint32_t), read_buffer, buf_size,
                &read_offset))
    goto fail;
  if (!read_mem(&str_count, sizeof(uint32_t), read_buffer, buf_size,
                &read_offset))
    goto fail;
  if (node_count == 0 || (size_t)node_count > buf_size / sizeof(AstNode))
    goto fail;

  // Restore the string table into the arena (NUL terminated for safety)
  if (str_count > 0) {
    if ((size_t)str_count > buf_size / sizeof(uint32_t))
      goto fail;
    strings = arena_alloc(arena, (size_t)str_count * sizeof(char *));
    if (!strings)
      goto fail;
    for (uint32_t i = 0; i < str_count; i++) {
      uint32_t slen = 0;
      if (!read_mem(&slen, sizeof(uint32_t), read_buffer, buf_size,
                    &read_offset))
        goto fail;
      if ((size_t)slen > buf_size - read_offset)
        goto fail;
      char *s = arena_alloc(arena, (size_t)slen + 1);
      if (!s)
        goto fail;
      if (!read_mem(s, slen, read_buffer, buf_size, &read_offset))
        goto fail;
      s[slen] = '\0';
      strings[i] = s;
    }
  }

  nodes = arena_alloc(arena, (size_t)node_count * sizeof(AstNode));
  if (!nodes)
    goto fail;
  memset(nodes, 0, (size_t)node_count * sizeof(AstNode));

  for (uint32_t i = 0; i < node_count; i++) {
    if (!read_mem(&nodes[i], sizeof(AstNode), read_buffer, buf_size,
                  &read_offset))
      goto fail;

    uint32_t dims = nodes[i].eval_type.array_dimens;
    nodes[i].eval_type.dim_sizes = NULL;
    if (dims > 0) {
      if (dims > 4096)
        goto fail;
      nodes[i].eval_type.dim_sizes =
          arena_alloc(arena, (size_t)dims * sizeof(AstNode *));
      if (!nodes[i].eval_type.dim_sizes)
        goto fail;
      for (uint32_t d = 0; d < dims; d++) {
        uint32_t idx = UINT32_MAX;
        if (!read_mem(&idx, sizeof(uint32_t), read_buffer, buf_size,
                      &read_offset))
          goto fail;
        nodes[i].eval_type.dim_sizes[d] =
            (idx < node_count) ? &nodes[idx] : NULL;
      }
    }

    DataType *dt2 = get_node_datatype(&nodes[i]);
    if (dt2) {
      uint32_t dims2 = dt2->array_dimens;
      dt2->dim_sizes = NULL;
      if (dims2 > 0) {
        if (dims2 > 4096)
          goto fail;
        dt2->dim_sizes = arena_alloc(arena, (size_t)dims2 * sizeof(AstNode *));
        if (!dt2->dim_sizes)
          goto fail;
        for (uint32_t d = 0; d < dims2; d++) {
          uint32_t idx = UINT32_MAX;
          if (!read_mem(&idx, sizeof(uint32_t), read_buffer, buf_size,
                        &read_offset))
            goto fail;
          dt2->dim_sizes[d] = (idx < node_count) ? &nodes[idx] : NULL;
        }
      }
    }
  }

  // Tagged pointer resolution
  for (uint32_t i = 0; i < node_count; i++) {
    AstNode *n = &nodes[i];
    void **ptrs = (void **)n;
    size_t num_ptrs = sizeof(AstNode) / sizeof(void *);
    for (size_t p = 0; p < num_ptrs; p++) {
      uint64_t val = (uint64_t)(uintptr_t)ptrs[p];
      if (val == 0)
        continue;
      uint64_t tag = val & TAG_MASK;
      uint32_t payload = (uint32_t)(val & ~TAG_MASK);
      if (tag == TAG_AST) {
        ptrs[p] = (payload < node_count) ? (void *)&nodes[payload] : NULL;
      } else if (tag == TAG_TOK) {
        ptrs[p] = (source_base && payload <= source_len)
                      ? (void *)(source_base + payload)
                      : NULL;
      } else if (tag == TAG_KWD) {
        ptrs[p] = (payload < typelistlen) ? (void *)typelist[payload] : NULL;
      } else if (tag == TAG_STR) {
        ptrs[p] =
            (strings && payload < str_count) ? (void *)strings[payload] : NULL;
      } else if (tag == TAG_NUL) {
        ptrs[p] = NULL;
      }
    }
    // Unnamed self parameter is intentionally NULL/4
    if (n->type == AST_PARAM && n->as.fn_param.id.start == NULL &&
        n->as.fn_param.id.len == 4) {
      n->as.fn_param.id.start = "self";
      n->as.fn_param.id.type = TOKEN_IDENTIF;
    }
  }

  free(read_buffer);
  return &nodes[0];

fail:
  if (fp)
    fclose(fp);
  free(comp_buf);
  free(read_buffer);
  return NULL;
}

static inline uint32_t hash_token(uint32_t hash, Token tok) {
  hash = combine_hash(hash, tok.type);
  if (tok.start && tok.len > 0 && (size_t)tok.start != (size_t)-1) {
    uint32_t str_hash = hash_string(tok.start, tok.len);
    hash = combine_hash(hash, str_hash);
  }
  return hash;
}

static inline uint32_t hash_datatype(uint32_t hash, DataType dt) {
  hash = hash_token(hash, dt.name);
  hash = combine_hash(hash, dt.ptr_depth);
  hash = combine_hash(hash, dt.array_dimens);
  hash = combine_hash(hash, dt.is_static);
  hash = combine_hash(hash, dt.is_mut);
  hash = combine_hash(hash, dt.is_threadlocal);
  hash = combine_hash(hash, dt.is_extern);
  return hash;
}

VisitResult compute_hash_enter(AstVisitor *visitor, AstNode *n) {
  (void)visitor; // Unused
  // If the hash is already computed skip traversing its children
  if (n->node_hash) {
    return VISIT_SKIP_CHILDREN;
  }
  return VISIT_CONTINUE;
}

void compute_hash_exit(AstVisitor *visitor, AstNode *n) {
  (void)visitor; // Unused
  // ast_traverse still calls exit_node even if VISIT_SKIP_CHILDREN was returned
  // so stop recomputing
  if (n->node_hash)
    return;

  uint32_t hash = combine_hash(2166136261u, n->type);

  switch (n->type) {
  case AST_BINOP:
    hash = hash_token(hash, n->as.binop.op);
    if (n->as.binop.left)
      hash = combine_hash(hash, n->as.binop.left->node_hash);
    if (n->as.binop.right)
      hash = combine_hash(hash, n->as.binop.right->node_hash);
    break;
  case AST_UOP:
  case AST_ADDR_OF:
  case AST_DEREF:
    hash = hash_token(hash, n->as.unop.op);
    hash = combine_hash(hash, n->as.unop.is_postfix);
    if (n->as.unop.operand)
      hash = combine_hash(hash, n->as.unop.operand->node_hash);
    break;
  case AST_ARRAY_LIT:
    for (AstNode *e = n->as.array_lit.elements; e; e = e->next)
      hash = combine_hash(hash, e->node_hash);
    break;
  case AST_VAR_DECL:
    hash = hash_token(hash, n->as.var_decl.id);
    hash = hash_datatype(hash, n->as.var_decl.type);
    if (n->as.var_decl.init)
      hash = combine_hash(hash, n->as.var_decl.init->node_hash);
    break;
  case AST_IF:
    if (n->as.if_check.check)
      hash = combine_hash(hash, n->as.if_check.check->node_hash);
    if (n->as.if_check.action)
      hash = combine_hash(hash, n->as.if_check.action->node_hash);
    if (n->as.if_check.elseAct)
      hash = combine_hash(hash, n->as.if_check.elseAct->node_hash);
    break;
  case AST_STRUCT:
    hash = hash_token(hash, n->as.struct_def.structn);
    hash = combine_hash(hash, n->as.struct_def.is_extern);
    for (AstNode *c = n->as.struct_def.contents; c; c = c->next)
      hash = combine_hash(hash, c->node_hash);
    break;
  case AST_UNION:
    hash = hash_token(hash, n->as.union_def.unionn);
    hash = combine_hash(hash, n->as.union_def.is_extern);
    for (AstNode *c = n->as.union_def.contents; c; c = c->next)
      hash = combine_hash(hash, c->node_hash);
    break;
  case AST_ENUM:
    hash = hash_token(hash, n->as.enum_def.enumn);
    for (AstNode *c = n->as.enum_def.contents; c; c = c->next)
      hash = combine_hash(hash, c->node_hash);
    break;
  case AST_ENUM_MEMBER:
    hash = hash_token(hash, n->as.enum_member.name);
    if (n->as.enum_member.val)
      hash = combine_hash(hash, n->as.enum_member.val->node_hash);
    break;
  case AST_DEFER:
    if (n->as.defer_stmt.contents)
      hash = combine_hash(hash, n->as.defer_stmt.contents->node_hash);
    break;
  case AST_FOR:
    if (n->as.for_loop.init)
      hash = combine_hash(hash, n->as.for_loop.init->node_hash);
    if (n->as.for_loop.check)
      hash = combine_hash(hash, n->as.for_loop.check->node_hash);
    if (n->as.for_loop.inc)
      hash = combine_hash(hash, n->as.for_loop.inc->node_hash);
    if (n->as.for_loop.action)
      hash = combine_hash(hash, n->as.for_loop.action->node_hash);
    break;
  case AST_WHILE:
    if (n->as.while_loop.check)
      hash = combine_hash(hash, n->as.while_loop.check->node_hash);
    if (n->as.while_loop.action)
      hash = combine_hash(hash, n->as.while_loop.action->node_hash);
    break;
  case AST_FUNC:
    hash = hash_token(hash, n->as.func_def.fn_name);
    hash = hash_datatype(hash, n->as.func_def.ret_type);
    hash = combine_hash(hash, n->as.func_def.is_extern);
    hash = combine_hash(hash, n->as.func_def.is_async);
    hash = combine_hash(hash, n->as.func_def.is_inline);
    for (AstNode *p = n->as.func_def.params; p; p = p->next)
      hash = combine_hash(hash, p->node_hash);
    if (n->as.func_def.block)
      hash = combine_hash(hash, n->as.func_def.block->node_hash);
    break;
  case AST_PARAM:
    hash = hash_token(hash, n->as.fn_param.id);
    hash = hash_datatype(hash, n->as.fn_param.type);
    break;
  case AST_RET:
    if (n->as.ret_stmt.expr)
      hash = combine_hash(hash, n->as.ret_stmt.expr->node_hash);
    break;
  case AST_BLOCK:
  case AST_PROGRAM:
    for (AstNode *s = n->as.block.first_stmt; s; s = s->next)
      hash = combine_hash(hash, s->node_hash);
    break;
  case AST_FUNC_CALL:
    if (n->as.func_call.caller)
      hash = combine_hash(hash, n->as.func_call.caller->node_hash);
    for (AstNode *a = n->as.func_call.args; a; a = a->next)
      hash = combine_hash(hash, a->node_hash);
    break;
  case AST_INDEX:
    if (n->as.index.base)
      hash = combine_hash(hash, n->as.index.base->node_hash);
    if (n->as.index.index)
      hash = combine_hash(hash, n->as.index.index->node_hash);
    break;
  case AST_MEMBER:
    hash = hash_token(hash, n->as.member.name);
    if (n->as.member.base)
      hash = combine_hash(hash, n->as.member.base->node_hash);
    break;
  case AST_SWITCH:
    if (n->as.switch_stmt.check)
      hash = combine_hash(hash, n->as.switch_stmt.check->node_hash);
    for (AstNode *c = n->as.switch_stmt.cases; c; c = c->next)
      hash = combine_hash(hash, c->node_hash);
    if (n->as.switch_stmt.default_case)
      hash = combine_hash(hash, n->as.switch_stmt.default_case->node_hash);
    break;
  case AST_CASE:
    if (n->as.case_stmt.val)
      hash = combine_hash(hash, n->as.case_stmt.val->node_hash);
    if (n->as.case_stmt.action)
      hash = combine_hash(hash, n->as.case_stmt.action->node_hash);
    break;
  case AST_EXTERN:
    for (AstNode *c = n->as.extern_block.contents; c; c = c->next)
      hash = combine_hash(hash, c->node_hash);
    break;
  case AST_USE:
    hash = hash_token(hash, n->as.use_stmt.path);
    if (n->as.use_stmt.alias.start)
      hash = hash_token(hash, n->as.use_stmt.alias);
    break;
  case AST_CAST:
    hash = hash_datatype(hash, n->as.cast.target);
    if (n->as.cast.op)
      hash = combine_hash(hash, n->as.cast.op->node_hash);
    break;
  case AST_SIZEOF:
    if (n->as.sizeof_expr.is_type)
      hash = hash_datatype(hash, n->as.sizeof_expr.target_type);
    else if (n->as.sizeof_expr.target_expr)
      hash = combine_hash(hash, n->as.sizeof_expr.target_expr->node_hash);
    break;
  case AST_IDENTIF:
  case AST_NUM_LIT:
  case AST_STR_LIT:
  case AST_CHAR_LIT:
  case AST_BOOL_LIT:
  case AST_NULL_LIT:
  case AST_BREAK:
  case AST_CONTINUE:
    hash = hash_token(hash, n->as.identif.val);
    break;
  default:
    break;
  }

  n->node_hash = hash;
}

uint32_t compute_node_hash(AstNode *root) {
  if (!root)
    return 0;

  AstVisitor visitor = {0};
  visitor.enter_node = compute_hash_enter;
  visitor.exit_node = compute_hash_exit;

  jmp_buf panic_env;
  visitor.panic_env = &panic_env;

  if (setjmp(panic_env) == 0) {
    ast_traverse(&visitor, root);
  } else {
    fprintf(stderr, "OOM encountered during hash computation.\n");
  }

  return root->node_hash;
}

typedef struct {
  Arena *arena;
  DeclMetadata *meta;
  HashMap *alias_map;
} ExtDeclDepData;

VisitResult ext_decl_dep_enter(AstVisitor *visitor, AstNode *node) {
  ExtDeclDepData *data = (ExtDeclDepData *)visitor->user_data;
  Arena *arena = data->arena;
  DeclMetadata *meta = data->meta;
  HashMap *alias_map = data->alias_map;

  if (node->type == AST_FUNC_CALL && node->as.func_call.caller) {
    Token dep_tok = {0};

    if (node->as.func_call.caller->type == AST_IDENTIF) {
      dep_tok = node->as.func_call.caller->as.identif.val;
    } else if (node->as.func_call.caller->type == AST_MEMBER) {
      AstNode *base = node->as.func_call.caller->as.member.base;
      Token mem_name = node->as.func_call.caller->as.member.name;

      // Format identifs
      if (base->type == AST_IDENTIF) {
        Token base_name = base->as.identif.val;

        // Attempt to resolve against local aliases
        if (alias_map) {
          Token *real_mod = map_get(alias_map, base_name.start, base_name.len);
          if (real_mod)
            base_name = *real_mod;
        }

        if (base_name.len > SIZE_MAX - mem_name.len - 2) {
          if (visitor->panic_env) {
            longjmp(*visitor->panic_env, 1);
          } else {
            fprintf(stderr, "Integer overflow encountered and visitor has no "
                            "panic env, aborting");
            abort();
          }
        }

        size_t combined_len = base_name.len + 1 + mem_name.len;
        char *combined = arena_alloc(arena, combined_len + 1);
        sprintf(combined, "%.*s_%.*s", (int)base_name.len, base_name.start,
                (int)mem_name.len, mem_name.start);

        dep_tok.start = combined;
        dep_tok.len = combined_len;
      } else {
        dep_tok = mem_name; // Fallback for complex member access
      }
    }

    if (dep_tok.start) {
      DepNode *dep = arena_alloc(arena, sizeof(DepNode));
      dep->name = dep_tok;
      dep->next = meta->calls_to;
      meta->calls_to = dep;
    }
  }

  // Extract Type Dependencies
  if (node->type == AST_VAR_DECL || node->type == AST_PARAM ||
      node->type == AST_FUNC || node->type == AST_CAST ||
      node->type == AST_SIZEOF) {
    DataType *dt = NULL;
    if (node->type == AST_VAR_DECL)
      dt = &node->as.var_decl.type;
    else if (node->type == AST_PARAM)
      dt = &node->as.fn_param.type;
    else if (node->type == AST_FUNC)
      dt = &node->as.func_def.ret_type;
    else if (node->type == AST_CAST)
      dt = &node->as.cast.target;
    else if (node->type == AST_SIZEOF && node->as.sizeof_expr.is_type)
      dt = &node->as.sizeof_expr.target_type;

    if (dt && dt->is_custom && dt->name.start) {
      Token dt_name = dt->name;
      int dot_idx = -1;
      for (unsigned int i = 0; i < dt_name.len; i++) {
        if (dt_name.start[i] == '.') {
          dot_idx = i;
          break;
        }
      }

      if (dot_idx != -1) {
        Token prefix = {dt_name.start, dot_idx, TOKEN_IDENTIF, 0, 0};
        Token suffix = {dt_name.start + dot_idx + 1, dt_name.len - dot_idx - 1,
                        TOKEN_IDENTIF, 0, 0};

        if (alias_map) {
          Token *real_mod = map_get(alias_map, prefix.start, prefix.len);
          if (real_mod)
            prefix = *real_mod;
        }

        size_t combined_len = prefix.len + 1 + suffix.len;
        char *combined = arena_alloc(arena, combined_len + 1);
        sprintf(combined, "%.*s_%.*s", (int)prefix.len, prefix.start,
                (int)suffix.len, suffix.start);
        dt_name.start = combined;
        dt_name.len = combined_len;
      }

      DepNode *dep = arena_alloc(arena, sizeof(DepNode));
      dep->name = dt_name;
      dep->next = meta->uses_types;
      meta->uses_types = dep;
    }
  }

  return VISIT_CONTINUE;
}

void extract_decl_dependencies(Arena *arena, AstNode *decl_root,
                               DeclMetadata *meta, HashMap *alias_map) {
  if (!decl_root)
    return;

  ExtDeclDepData data = {arena, meta, alias_map};
  AstVisitor visitor = {0};
  visitor.user_data = &data;
  visitor.enter_node = ext_decl_dep_enter;

  jmp_buf panic_env;
  visitor.panic_env = &panic_env;

  if (setjmp(panic_env) == 0) {
    ast_traverse(&visitor, decl_root);
  } else {
    fprintf(stderr, "OOM encountered during dependency extraction.\n");
  }
}

// Generates the Declaration metadata for an entire module
DeclMetadata *analyze_module_declarations(Arena *arena, AstNode *module_root) {
  if (!module_root || module_root->type != AST_PROGRAM)
    return NULL;

  HashMap alias_map;
  map_init(&alias_map, arena, 32);

  // Extract aliased module paths
  AstNode *stmt = module_root->as.block.first_stmt;
  while (stmt) {
    if (stmt->type == AST_USE) {
      Token path = stmt->as.use_stmt.path;
      if (path.len > 2) {
        const char *raw = path.start + 1;
        int raw_len = path.len - 2;
        const char *mod_name = raw;
        int mod_name_len = raw_len;
        for (int i = raw_len - 1; i >= 0; i--) {
          if (raw[i] == '/') {
            mod_name = raw + i + 1;
            mod_name_len = raw_len - (i + 1);
            break;
          }
        }
        Token alias = stmt->as.use_stmt.alias;
        Token *mod_tok = arena_alloc(arena, sizeof(Token));
        mod_tok->start = mod_name;
        mod_tok->len = mod_name_len;
        mod_tok->type = TOKEN_IDENTIF;

        if (alias.len > 0) {
          map_set(&alias_map, alias.start, alias.len, mod_tok);
        } else {
          map_set(&alias_map, mod_name, mod_name_len, mod_tok);
        }
      }
    }
    stmt = stmt->next;
  }

  DeclMetadata *head = NULL;
  DeclMetadata *tail = NULL;

  stmt = module_root->as.block.first_stmt;
  while (stmt) {
    Token name = {0};

    // Extract identifiers for top-level constructs
    if (stmt->type == AST_FUNC)
      name = stmt->as.func_def.fn_name;
    else if (stmt->type == AST_STRUCT)
      name = stmt->as.struct_def.structn;
    else if (stmt->type == AST_UNION)
      name = stmt->as.union_def.unionn;
    else if (stmt->type == AST_ENUM)
      name = stmt->as.enum_def.enumn;
    else if (stmt->type == AST_VAR_DECL)
      name = stmt->as.var_decl.id;

    if (name.start) {
      DeclMetadata *meta = arena_alloc(arena, sizeof(DeclMetadata));
      meta->name = name;
      meta->type = stmt->type;
      meta->src_start = stmt->src_start;
      meta->src_end = stmt->src_end;

      meta->node_hash = compute_node_hash(stmt);

      meta->calls_to = NULL;
      meta->uses_types = NULL;
      meta->is_dirty = false;
      meta->next = NULL;

      extract_decl_dependencies(arena, stmt, meta, &alias_map);

      if (!head)
        head = tail = meta;
      else {
        tail->next = meta;
        tail = meta;
      }
    }
    stmt = stmt->next;
  }

  map_free_buckets(&alias_map);
  return head;
}

bool token_match(Token a, Token b) {
  if (a.len != b.len)
    return false;
  if (a.start == b.start)
    return true;
  if (!a.start || !b.start)
    return false;
  return memcmp(a.start, b.start, a.len) == 0;
}

DeclMetadata *find_decl_by_name(DeclMetadata *list, Token name) {
  for (DeclMetadata *curr = list; curr != NULL; curr = curr->next) {
    if (token_match(curr->name, name)) {
      return curr;
    }
  }
  return NULL;
}

void propagate_declaration_invalidation(DeclMetadata *old_cached_decls,
                                        DeclMetadata *new_parsed_decls) {
  if (!new_parsed_decls)
    return;

  size_t total_decls = 0;

  for (DeclMetadata *n = new_parsed_decls; n != NULL; n = n->next) {
    total_decls++;

    DeclMetadata *old = find_decl_by_name(old_cached_decls, n->name);
    if (!old) {
      // Its a completely new function/struct declaration
      n->is_dirty = true;
    } else if (old->node_hash != n->node_hash) {
      // The signature or internal body expression changed
      n->is_dirty = true;
    } else {
      // Unchanged on its own merits, but pending dependency checks
      n->is_dirty = false;
    }
  }

  if (total_decls == 0)
    return;

  DeclMetadata **worklist = malloc(sizeof(DeclMetadata *) * total_decls);
  size_t wl_top = 0;

  for (DeclMetadata *n = new_parsed_decls; n != NULL; n = n->next) {
    if (n->is_dirty) {
      worklist[wl_top++] = n;
    }
  }

  while (wl_top > 0) {
    DeclMetadata *dirty_item = worklist[--wl_top];

    // Scan all other declarations to see if they depend on this newly dirtied
    // item
    for (DeclMetadata *n = new_parsed_decls; n != NULL; n = n->next) {
      if (n->is_dirty)
        continue;

      bool structural_dependency_found = false;

      // Check if n calls the dirty function/method
      for (DepNode *dep = n->calls_to; dep != NULL; dep = dep->next) {
        if (token_match(dep->name, dirty_item->name)) {
          structural_dependency_found = true;
          break;
        }
      }

      // Check if n relies on the dirty type (struct, union, enum, etc.)
      if (!structural_dependency_found) {
        for (DepNode *dep = n->uses_types; dep != NULL; dep = dep->next) {
          if (token_match(dep->name, dirty_item->name)) {
            structural_dependency_found = true;
            break;
          }
        }
      }

      // If a dependency is spotted, mark it dirty and push to track its
      // downstream callers
      if (structural_dependency_found) {
        n->is_dirty = true;
        worklist[wl_top++] = n;
      }
    }
  }

  free(worklist);
}

void cache_write_decl_meta(const char *path, DeclMetadata *meta,
                           const char *src_base) {
  FILE *fp = fopen(path, "wb");
  if (!fp)
    return;

  uint32_t count = 0;
  for (DeclMetadata *m = meta; m; m = m->next)
    count++;
  fwrite(&count, sizeof(uint32_t), 1, fp);

  for (DeclMetadata *m = meta; m; m = m->next) {
    // Write Name & Hash
    fwrite(&m->name.len, sizeof(uint32_t), 1, fp);
    fwrite(m->name.start, 1, m->name.len, fp);
    fwrite(&m->node_hash, sizeof(uint32_t), 1, fp);

    uint32_t start_off = (m->src_start && m->src_start >= src_base)
                             ? (uint32_t)(m->src_start - src_base)
                             : UINT32_MAX;
    uint32_t end_off = (m->src_end && m->src_end >= src_base)
                           ? (uint32_t)(m->src_end - src_base)
                           : UINT32_MAX;
    fwrite(&start_off, sizeof(uint32_t), 1, fp);
    fwrite(&end_off, sizeof(uint32_t), 1, fp);

    // Write Calls Dependencies
    uint32_t dep_count = 0;
    for (DepNode *d = m->calls_to; d; d = d->next)
      dep_count++;
    fwrite(&dep_count, sizeof(uint32_t), 1, fp);
    for (DepNode *d = m->calls_to; d; d = d->next) {
      fwrite(&d->name.len, sizeof(uint32_t), 1, fp);
      fwrite(d->name.start, 1, d->name.len, fp);
    }

    // Write Type Dependencies
    dep_count = 0;
    for (DepNode *d = m->uses_types; d; d = d->next)
      dep_count++;
    fwrite(&dep_count, sizeof(uint32_t), 1, fp);
    for (DepNode *d = m->uses_types; d; d = d->next) {
      fwrite(&d->name.len, sizeof(uint32_t), 1, fp);
      fwrite(d->name.start, 1, d->name.len, fp);
    }
  }
  fclose(fp);
}

static inline bool safe_fread(void *ptr, size_t size, size_t nmemb, FILE *fp) {
  return fread(ptr, size, nmemb, fp) == nmemb;
}

DeclMetadata *cache_read_decl_meta(Arena *arena, const char *path,
                                   const char *src_base) {
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return NULL;

  uint32_t count = 0;
  if (fread(&count, sizeof(uint32_t), 1, fp) != 1) {
    fclose(fp);
    return NULL;
  }

  DeclMetadata *head = NULL, *tail = NULL;
  for (uint32_t i = 0; i < count; i++) {
    DeclMetadata *m = arena_alloc(arena, sizeof(DeclMetadata));
    memset(m, 0, sizeof(DeclMetadata));

    // Read Name inline to survive source file modifications
    if (!safe_fread(&m->name.len, sizeof(uint32_t), 1, fp)) {
      fclose(fp);
      return NULL;
    }
    char *name_str = arena_alloc(arena, m->name.len);
    if (!safe_fread(name_str, 1, m->name.len, fp)) {
      fclose(fp);
      return NULL;
    }
    m->name.start = name_str;
    m->name.type = TOKEN_IDENTIF;

    if (!safe_fread(&m->node_hash, sizeof(uint32_t), 1, fp)) {
      fclose(fp);
      return NULL;
    }

    uint32_t start_off, end_off;
    if (!safe_fread(&start_off, sizeof(uint32_t), 1, fp)) {
      fclose(fp);
      return NULL;
    }
    if (!safe_fread(&end_off, sizeof(uint32_t), 1, fp)) {
      fclose(fp);
      return NULL;
    }
    m->src_start = (start_off == UINT32_MAX) ? NULL : (src_base + start_off);
    m->src_end = (end_off == UINT32_MAX) ? NULL : (src_base + end_off);

    uint32_t dep_count;

    // Read Calls
    if (!safe_fread(&dep_count, sizeof(uint32_t), 1, fp)) {
      fclose(fp);
      return NULL;
    }
    for (uint32_t j = 0; j < dep_count; j++) {
      DepNode *d = arena_alloc(arena, sizeof(DepNode));
      if (!safe_fread(&d->name.len, sizeof(uint32_t), 1, fp)) {
        fclose(fp);
        return NULL;
      }
      char *d_name = arena_alloc(arena, d->name.len);
      if (!safe_fread(d_name, 1, d->name.len, fp)) {
        fclose(fp);
        return NULL;
      }
      d->name.start = d_name;
      d->next = m->calls_to;
      m->calls_to = d;
    }

    // Read Types
    if (!safe_fread(&dep_count, sizeof(uint32_t), 1, fp)) {
      fclose(fp);
      return NULL;
    }
    for (uint32_t j = 0; j < dep_count; j++) {
      DepNode *d = arena_alloc(arena, sizeof(DepNode));
      if (!safe_fread(&d->name.len, sizeof(uint32_t), 1, fp)) {
        fclose(fp);
        return NULL;
      }
      char *d_name = arena_alloc(arena, d->name.len);
      if (!safe_fread(d_name, 1, d->name.len, fp)) {
        fclose(fp);
        return NULL;
      }
      d->name.start = d_name;
      d->next = m->uses_types;
      m->uses_types = d;
    }

    if (!head)
      head = tail = m;
    else {
      tail->next = m;
      tail = m;
    }
  }
  fclose(fp);
  return head;
}
