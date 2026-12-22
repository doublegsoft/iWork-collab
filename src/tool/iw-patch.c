/*
**    ▄▄▄▄  ▄▄▄  ▄▄▄▄                   
** ▀▀ ▀███  ███  ███▀            ▄▄     
** ██  ███  ███  ███ ▄███▄ ████▄ ██ ▄█▀ 
** ██  ███▄▄███▄▄███ ██ ██ ██ ▀▀ ████   
** ██▄  ▀████▀████▀  ▀███▀ ██    ██ ▀█▄ 
*/
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  OP_INSERT_BOF,
  OP_INSERT_EOF,
  OP_INSERT_BEFORE,
  OP_INSERT_AFTER,
  OP_REPLACE,
  OP_DELETE
} OpKind;

typedef struct {
  OpKind kind;
  size_t start_line;
  size_t end_line;
  char** lines;
  size_t line_count;
  size_t dsl_line;
} PatchOp;

typedef struct {
  char* path;
  char* checksum;
  PatchOp* ops;
  size_t op_count;
  size_t op_cap;
} FilePatch;

typedef struct {
  FilePatch* files;
  size_t file_count;
  size_t file_cap;
  int indexing;
  int atomic;
} PatchDoc;

typedef struct {
  const char* src;
  size_t len;
  size_t pos;
  size_t line;
} Parser;

typedef struct {
  size_t start;
  size_t del_count;
  char** new_lines;
  size_t new_count;
  size_t order;
  size_t dsl_line;
} Edit;

typedef struct {
  char** lines;
  size_t count;
  size_t cap;
} LineBuf;

typedef struct {
  char* path;
  LineBuf buf;
} PatchedFile;

static void* xmalloc(size_t size) {
  void* p = malloc(size == 0 ? 1 : size);
  if (!p) {
    fprintf(stderr, "Error: out of memory\n");
    exit(EXIT_FAILURE);
  }
  return p;
}

static void* xrealloc(void* ptr, size_t size) {
  void* p = realloc(ptr, size == 0 ? 1 : size);
  if (!p) {
    fprintf(stderr, "Error: out of memory\n");
    exit(EXIT_FAILURE);
  }
  return p;
}

static char* xstrndup(const char* s, size_t n) {
  char* copy = (char*)xmalloc(n + 1);
  if (n > 0) {
    memcpy(copy, s, n);
  }
  copy[n] = '\0';
  return copy;
}

static char* xstrdup(const char* s) {
  return xstrndup(s, strlen(s));
}

static const char* path_basename(const char* path) {
  const char* slash = strrchr(path, '/');
  const char* bslash = strrchr(path, '\\');
  const char* sep = slash > bslash ? slash : bslash;
  return sep ? sep + 1 : path;
}

static char* read_entire_file(const char* path, size_t* out_len) {
  FILE* fp = fopen(path, "rb");
  if (!fp) {
    fprintf(stderr, "Error: cannot open '%s': %s\n", path, strerror(errno));
    return NULL;
  }
  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return NULL;
  }
  long sz = ftell(fp);
  if (sz < 0) {
    fclose(fp);
    return NULL;
  }
  rewind(fp);

  size_t len = (size_t)sz;
  char* buf = (char*)xmalloc(len + 1);
  size_t n = fread(buf, 1, len, fp);
  buf[n] = '\0';
  fclose(fp);

  if (out_len) {
    *out_len = n;
  }
  return buf;
}

static void line_buf_push(LineBuf* lb, char* owned_line) {
  if (lb->count == lb->cap) {
    lb->cap = lb->cap == 0 ? 16 : lb->cap * 2;
    lb->lines = (char**)xrealloc(lb->lines, lb->cap * sizeof(char*));
  }
  lb->lines[lb->count++] = owned_line;
}

static void line_buf_free(LineBuf* lb) {
  for (size_t i = 0; i < lb->count; i++) {
    free(lb->lines[i]);
  }
  free(lb->lines);
  lb->lines = NULL;
  lb->count = 0;
  lb->cap = 0;
}

static LineBuf split_lines(const char* text, size_t len) {
  LineBuf lb = {NULL, 0, 0};
  size_t i = 0;
  while (i < len) {
    size_t start = i;
    while (i < len && text[i] != '\n') {
      i++;
    }
    size_t end = i;
    if (end > start && text[end - 1] == '\r') {
      end--;
    }
    line_buf_push(&lb, xstrndup(text + start, end - start));
    if (i < len && text[i] == '\n') {
      i++;
    }
  }
  return lb;
}

static void free_patch_doc(PatchDoc* doc) {
  for (size_t i = 0; i < doc->file_count; i++) {
    FilePatch* fp = &doc->files[i];
    free(fp->path);
    free(fp->checksum);
    for (size_t j = 0; j < fp->op_count; j++) {
      PatchOp* op = &fp->ops[j];
      for (size_t k = 0; k < op->line_count; k++) {
        free(op->lines[k]);
      }
      free(op->lines);
    }
    free(fp->ops);
  }
  free(doc->files);
}

static void parser_advance(Parser* p, size_t n) {
  for (size_t i = 0; i < n && p->pos < p->len; i++) {
    if (p->src[p->pos] == '\n') {
      p->line++;
    }
    p->pos++;
  }
}

static void skip_horiz_ws(Parser* p) {
  while (p->pos < p->len && (p->src[p->pos] == ' ' || p->src[p->pos] == '\t')) {
    p->pos++;
  }
}

static void skip_ws_and_comments(Parser* p) {
  while (p->pos < p->len) {
    char c = p->src[p->pos];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      parser_advance(p, 1);
    } else if (c == '/' && p->pos + 1 < p->len && p->src[p->pos + 1] == '/') {
      while (p->pos < p->len && p->src[p->pos] != '\n') {
        p->pos++;
      }
    } else {
      break;
    }
  }
}

static int starts_with(const Parser* p, const char* kw) {
  size_t klen = strlen(kw);
  if (p->pos + klen > p->len) {
    return 0;
  }
  return memcmp(p->src + p->pos, kw, klen) == 0;
}

static char* parse_quoted_string(Parser* p) {
  if (p->pos >= p->len || (p->src[p->pos] != '\'' && p->src[p->pos] != '"')) {
    fprintf(stderr, "Syntax error at line %zu: expected quoted string\n", p->line);
    return NULL;
  }
  char quote = p->src[p->pos++];
  size_t start = p->pos;
  while (p->pos < p->len && p->src[p->pos] != quote) {
    if (p->src[p->pos] == '\n') {
      fprintf(stderr, "Syntax error at line %zu: unterminated string\n", p->line);
      return NULL;
    }
    p->pos++;
  }
  if (p->pos >= p->len) {
    fprintf(stderr, "Syntax error at line %zu: unterminated string\n", p->line);
    return NULL;
  }
  char* out = xstrndup(p->src + start, p->pos - start);
  p->pos++;
  return out;
}

static int parse_uint(Parser* p, size_t* out_val) {
  if (p->pos >= p->len || !isdigit((unsigned char)p->src[p->pos])) {
    return 0;
  }
  size_t val = 0;
  while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) {
    val = val * 10 + (size_t)(p->src[p->pos] - '0');
    p->pos++;
  }
  *out_val = val;
  return 1;
}

static int skip_annotation(Parser* p, PatchDoc* doc, FilePatch* cur_file) {
  size_t ann_line = p->line;
  p->pos++; /* skip '@' */
  size_t name_start = p->pos;
  while (p->pos < p->len && (isalnum((unsigned char)p->src[p->pos]) || p->src[p->pos] == '_')) {
    p->pos++;
  }
  size_t name_len = p->pos - name_start;
  skip_horiz_ws(p);

  if (p->pos >= p->len || p->src[p->pos] != '(') {
    return 1;
  }

  p->pos++; /* skip '(' */
  size_t arg_start = p->pos;
  int depth = 1;
  while (p->pos < p->len && depth > 0) {
    char c = p->src[p->pos];
    if (c == '\'' || c == '"') {
      char q = c;
      parser_advance(p, 1);
      while (p->pos < p->len && p->src[p->pos] != q) {
        parser_advance(p, 1);
      }
      if (p->pos < p->len) {
        parser_advance(p, 1);
      }
      continue;
    }
    if (c == '(') {
      depth++;
    } else if (c == ')') {
      depth--;
    }
    parser_advance(p, 1);
  }
  if (depth != 0) {
    fprintf(stderr, "Syntax error at line %zu: unclosed annotation '('\n", ann_line);
    return 0;
  }

  size_t arg_len = (p->pos - 1) - arg_start;
  if (doc && name_len == 5 && memcmp(p->src + name_start, "patch", 5) == 0) {
    char* args = xstrndup(p->src + arg_start, arg_len);
    if (strstr(args, "atomic=false")) {
      doc->atomic = 0;
    }
    if (strstr(args, "indexing=0")) {
      doc->indexing = 0;
    }
    free(args);
  } else if (cur_file && name_len == 8 && memcmp(p->src + name_start, "checksum", 8) == 0) {
    char* args = xstrndup(p->src + arg_start, arg_len);
    char* eq = strchr(args, '\'');
    if (eq) {
      char* endq = strchr(eq + 1, '\'');
      if (endq) {
        free(cur_file->checksum);
        cur_file->checksum = xstrndup(eq + 1, (size_t)(endq - (eq + 1)));
      }
    }
    free(args);
  }
  return 1;
}

static int is_closing_heredoc_line(const char* s, size_t len) {
  size_t i = 0;
  while (i < len && (s[i] == ' ' || s[i] == '\t')) {
    i++;
  }
  if (i + 3 > len || memcmp(s + i, ">>>", 3) != 0) {
    return 0;
  }
  i += 3;
  while (i < len && (s[i] == ' ' || s[i] == '\t')) {
    i++;
  }
  if (i == len) {
    return 1;
  }
  if (i + 1 < len && s[i] == '/' && s[i + 1] == '/') {
    return 1;
  }
  return 0;
}

static int parse_content_block(Parser* p, char*** out_lines, size_t* out_count) {
  size_t block_line = p->line;
  if (!starts_with(p, "<<<")) {
    fprintf(stderr, "Syntax error at line %zu: expected '<<<'\n", p->line);
    return 0;
  }
  p->pos += 3;
  skip_horiz_ws(p);

  LineBuf lb = {NULL, 0, 0};

  if (p->pos < p->len && p->src[p->pos] != '\n' && p->src[p->pos] != '\r') {
    size_t start = p->pos;
    while (p->pos < p->len && p->src[p->pos] != '\n') {
      if (starts_with(p, ">>>")) {
        line_buf_push(&lb, xstrndup(p->src + start, p->pos - start));
        p->pos += 3;
        *out_lines = lb.lines;
        *out_count = lb.count;
        return 1;
      }
      p->pos++;
    }
    fprintf(stderr, "Syntax error at line %zu: unclosed inline '<<<'\n", block_line);
    line_buf_free(&lb);
    return 0;
  }

  if (p->pos < p->len && p->src[p->pos] == '\r') {
    p->pos++;
  }
  if (p->pos < p->len && p->src[p->pos] == '\n') {
    parser_advance(p, 1);
  }

  while (p->pos < p->len) {
    size_t line_start = p->pos;
    while (p->pos < p->len && p->src[p->pos] != '\n') {
      p->pos++;
    }
    size_t line_end = p->pos;
    if (line_end > line_start && p->src[line_end - 1] == '\r') {
      line_end--;
    }

    if (is_closing_heredoc_line(p->src + line_start, line_end - line_start)) {
      if (p->pos < p->len && p->src[p->pos] == '\n') {
        parser_advance(p, 1);
      }
      *out_lines = lb.lines;
      *out_count = lb.count;
      return 1;
    }

    line_buf_push(&lb, xstrndup(p->src + line_start, line_end - line_start));
    if (p->pos < p->len && p->src[p->pos] == '\n') {
      parser_advance(p, 1);
    }
  }

  fprintf(stderr, "Syntax error at line %zu: unterminated '<<<' block\n", block_line);
  line_buf_free(&lb);
  return 0;
}

static int parse_range(Parser* p, size_t* out_start, size_t* out_end) {
  size_t a = 0;
  if (!parse_uint(p, &a)) {
    fprintf(stderr, "Syntax error at line %zu: expected line number\n", p->line);
    return 0;
  }
  size_t b = a;
  if (starts_with(p, "..")) {
    p->pos += 2;
    if (!parse_uint(p, &b)) {
      fprintf(stderr, "Syntax error at line %zu: expected end line after '..'\n", p->line);
      return 0;
    }
  }
  *out_start = a;
  *out_end = b;
  return 1;
}

static FilePatch* patch_doc_add_file(PatchDoc* doc, char* owned_path) {
  if (doc->file_count == doc->file_cap) {
    doc->file_cap = doc->file_cap == 0 ? 4 : doc->file_cap * 2;
    doc->files = (FilePatch*)xrealloc(doc->files, doc->file_cap * sizeof(FilePatch));
  }
  FilePatch* fp = &doc->files[doc->file_count++];
  memset(fp, 0, sizeof(FilePatch));
  fp->path = owned_path;
  return fp;
}

static void file_patch_add_op(FilePatch* fp, PatchOp op) {
  if (fp->op_count == fp->op_cap) {
    fp->op_cap = fp->op_cap == 0 ? 8 : fp->op_cap * 2;
    fp->ops = (PatchOp*)xrealloc(fp->ops, fp->op_cap * sizeof(PatchOp));
  }
  fp->ops[fp->op_count++] = op;
}

static int parse_single_op(Parser* p, FilePatch* fp) {
  char c = p->src[p->pos];
  PatchOp op;
  memset(&op, 0, sizeof(op));
  op.dsl_line = p->line;

  if (c == '+') {
    p->pos++;
    skip_horiz_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '^') {
      p->pos++;
      size_t line_no = 0;
      if (parse_uint(p, &line_no)) {
        op.kind = OP_INSERT_BEFORE;
        op.start_line = line_no;
      } else {
        op.kind = OP_INSERT_BOF;
      }
    } else if (p->pos < p->len && p->src[p->pos] == '$') {
      p->pos++;
      op.kind = OP_INSERT_EOF;
    } else {
      size_t line_no = 0;
      if (!parse_uint(p, &line_no) || p->pos >= p->len || p->src[p->pos] != '$') {
        fprintf(stderr, "Syntax error at line %zu: expected '^', '$', '^N', or 'N$' after '+'\n", op.dsl_line);
        return 0;
      }
      p->pos++;
      op.kind = OP_INSERT_AFTER;
      op.start_line = line_no;
    }
    skip_ws_and_comments(p);
    if (!parse_content_block(p, &op.lines, &op.line_count)) {
      return 0;
    }
    file_patch_add_op(fp, op);
    return 1;
  }

  if (c == '~') {
    p->pos++;
    skip_horiz_ws(p);
    op.kind = OP_REPLACE;
    if (!parse_range(p, &op.start_line, &op.end_line)) {
      return 0;
    }
    skip_ws_and_comments(p);
    if (!parse_content_block(p, &op.lines, &op.line_count)) {
      return 0;
    }
    file_patch_add_op(fp, op);
    return 1;
  }

  if (c == '-') {
    p->pos++;
    skip_horiz_ws(p);
    op.kind = OP_DELETE;
    if (!parse_range(p, &op.start_line, &op.end_line)) {
      return 0;
    }
    file_patch_add_op(fp, op);
    return 1;
  }

  fprintf(stderr, "Syntax error at line %zu: unexpected token '%c'\n", p->line, c);
  return 0;
}

static int parse_file_block(Parser* p, PatchDoc* doc) {
  p->pos += 4; /* skip 'file' */
  skip_ws_and_comments(p);

  char* path = parse_quoted_string(p);
  if (!path) {
    return 0;
  }

  skip_ws_and_comments(p);
  if (p->pos >= p->len || p->src[p->pos] != '<') {
    fprintf(stderr, "Syntax error at line %zu: expected '<' after file path\n", p->line);
    free(path);
    return 0;
  }
  p->pos++; /* skip '<' */

  FilePatch* fp = patch_doc_add_file(doc, path);

  while (p->pos < p->len) {
    skip_ws_and_comments(p);
    if (p->pos >= p->len) {
      fprintf(stderr, "Syntax error at line %zu: unexpected EOF inside file block\n", p->line);
      return 0;
    }
    char c = p->src[p->pos];
    if (c == '>') {
      p->pos++;
      return 1;
    }
    if (c == '@') {
      if (!skip_annotation(p, doc, fp)) {
        return 0;
      }
      continue;
    }
    if (!parse_single_op(p, fp)) {
      return 0;
    }
  }

  fprintf(stderr, "Syntax error at line %zu: unclosed file block '<'\n", p->line);
  return 0;
}

static int parse_patch_dsl(const char* src, size_t len, PatchDoc* doc) {
  memset(doc, 0, sizeof(PatchDoc));
  doc->indexing = 1;
  doc->atomic = 1;

  FilePatch* bare_fp = NULL;
  Parser p = {src, len, 0, 1};

  while (p.pos < p.len) {
    skip_ws_and_comments(&p);
    if (p.pos >= p.len) {
      break;
    }
    char c = p.src[p.pos];
    if (c == '@') {
      if (!skip_annotation(&p, doc, bare_fp)) {
        return 0;
      }
    } else if (starts_with(&p, "file") &&
               (p.pos + 4 < p.len && (isspace((unsigned char)p.src[p.pos + 4]) || p.src[p.pos + 4] == '\'' || p.src[p.pos + 4] == '"'))) {
      if (bare_fp) {
        fprintf(stderr, "Syntax error at line %zu: cannot mix top-level ops and 'file' blocks\n", p.line);
        return 0;
      }
      if (!parse_file_block(&p, doc)) {
        return 0;
      }
    } else if (c == '+' || c == '~' || c == '-') {
      if (doc->file_count > 0 && !bare_fp) {
        fprintf(stderr, "Syntax error at line %zu: unexpected op outside 'file' block\n", p.line);
        return 0;
      }
      if (!bare_fp) {
        bare_fp = patch_doc_add_file(doc, NULL);
      }
      if (!parse_single_op(&p, bare_fp)) {
        return 0;
      }
    } else {
      fprintf(stderr, "Syntax error at line %zu: expected '@...', 'file', '+', '~', or '-'\n", p.line);
      return 0;
    }
  }
  return 1;
}

static const FilePatch* select_file_patch(const PatchDoc* doc, const char* source_path) {
  if (doc->file_count == 0) {
    fprintf(stderr, "Error: no patch operations found in patch file\n");
    return NULL;
  }
  if (doc->file_count == 1) {
    return &doc->files[0];
  }

  for (size_t i = 0; i < doc->file_count; i++) {
    if (doc->files[i].path && strcmp(doc->files[i].path, source_path) == 0) {
      return &doc->files[i];
    }
  }

  const char* target_base = path_basename(source_path);
  const FilePatch* matched = NULL;
  for (size_t i = 0; i < doc->file_count; i++) {
    if (doc->files[i].path && strcmp(path_basename(doc->files[i].path), target_base) == 0) {
      if (matched) {
        fprintf(stderr, "Error: multiple file blocks match '%s'\n", source_path);
        return NULL;
      }
      matched = &doc->files[i];
    }
  }

  if (!matched) {
    fprintf(stderr, "Error: no file block in patch matches '%s'\n", source_path);
  }
  return matched;
}

static int cmp_edit(const void* a, const void* b) {
  const Edit* ea = (const Edit*)a;
  const Edit* eb = (const Edit*)b;
  if (ea->start != eb->start) {
    return ea->start < eb->start ? -1 : 1;
  }
  if (ea->del_count != eb->del_count) {
    return ea->del_count < eb->del_count ? -1 : 1;
  }
  if (ea->order != eb->order) {
    return ea->order < eb->order ? -1 : 1;
  }
  return 0;
}

static int apply_file_patch(const FilePatch* fp, const char* source_path, PatchedFile* out_file) {
  size_t raw_len = 0;
  char* raw = read_entire_file(source_path, &raw_len);
  if (!raw) {
    return 0;
  }

  LineBuf buf = split_lines(raw, raw_len);
  free(raw);

  size_t orig_count = buf.count;
  Edit* edits = (Edit*)xmalloc((fp->op_count == 0 ? 1 : fp->op_count) * sizeof(Edit));

  for (size_t i = 0; i < fp->op_count; i++) {
    const PatchOp* op = &fp->ops[i];
    Edit e;
    e.new_lines = op->lines;
    e.new_count = op->line_count;
    e.order = i;
    e.dsl_line = op->dsl_line;

    switch (op->kind) {
      case OP_INSERT_BOF:
        e.start = 0;
        e.del_count = 0;
        break;
      case OP_INSERT_EOF:
        e.start = orig_count;
        e.del_count = 0;
        break;
      case OP_INSERT_BEFORE:
        if (op->start_line < 1 || op->start_line > orig_count + 1) {
          fprintf(stderr, "Error (%s, dsl line %zu): insert line %zu out of range [1..%zu]\n",
                  source_path, op->dsl_line, op->start_line, orig_count + 1);
          free(edits);
          line_buf_free(&buf);
          return 0;
        }
        e.start = op->start_line - 1;
        e.del_count = 0;
        break;
      case OP_INSERT_AFTER:
        if (op->start_line < 1 || op->start_line > orig_count) {
          fprintf(stderr, "Error (%s, dsl line %zu): insert line %zu out of range [1..%zu]\n",
                  source_path, op->dsl_line, op->start_line, orig_count);
          free(edits);
          line_buf_free(&buf);
          return 0;
        }
        e.start = op->start_line;
        e.del_count = 0;
        break;
      case OP_REPLACE:
      case OP_DELETE:
        if (op->start_line < 1 || op->start_line > op->end_line || op->end_line > orig_count) {
          fprintf(stderr, "Error (%s, dsl line %zu): range %zu..%zu out of range [1..%zu]\n",
                  source_path, op->dsl_line, op->start_line, op->end_line, orig_count);
          free(edits);
          line_buf_free(&buf);
          return 0;
        }
        e.start = op->start_line - 1;
        e.del_count = op->end_line - op->start_line + 1;
        break;
    }
    edits[i] = e;
  }

  if (fp->op_count > 1) {
    qsort(edits, fp->op_count, sizeof(Edit), cmp_edit);
    for (size_t i = 1; i < fp->op_count; i++) {
      size_t prev_end = edits[i - 1].start + edits[i - 1].del_count;
      if (prev_end > edits[i].start) {
        fprintf(stderr, "Error (%s): overlapping edits at dsl lines %zu and %zu\n",
                source_path, edits[i - 1].dsl_line, edits[i].dsl_line);
        free(edits);
        line_buf_free(&buf);
        return 0;
      }
    }
  }

  /* 从大行号到小行号倒序应用，避免行号漂移 */
  for (size_t i = fp->op_count; i > 0; i--) {
    const Edit* e = &edits[i - 1];
    size_t needed = buf.count - e->del_count + e->new_count;
    if (needed > buf.cap) {
      while (buf.cap < needed) {
        buf.cap = buf.cap == 0 ? 16 : buf.cap * 2;
      }
      buf.lines = (char**)xrealloc(buf.lines, buf.cap * sizeof(char*));
    }

    for (size_t k = 0; k < e->del_count; k++) {
      free(buf.lines[e->start + k]);
    }

    size_t tail_idx = e->start + e->del_count;
    size_t tail_count = buf.count - tail_idx;
    if (tail_count > 0 && e->new_count != e->del_count) {
      memmove(&buf.lines[e->start + e->new_count],
              &buf.lines[tail_idx],
              tail_count * sizeof(char*));
    }

    for (size_t k = 0; k < e->new_count; k++) {
      buf.lines[e->start + k] = xstrdup(e->new_lines[k]);
    }
    buf.count = needed;
  }

  free(edits);
  out_file->path = xstrdup(source_path);
  out_file->buf = buf;
  return 1;
}

static int write_patched_file(const PatchedFile* pf) {
  FILE* fp = fopen(pf->path, "wb");
  if (!fp) {
    fprintf(stderr, "Error: cannot write '%s': %s\n", pf->path, strerror(errno));
    return 0;
  }
  for (size_t i = 0; i < pf->buf.count; i++) {
    fprintf(fp, "%s\n", pf->buf.lines[i]);
  }
  fclose(fp);
  return 1;
}

static void print_patched_file(const PatchedFile* pf) {
  for (size_t i = 0; i < pf->buf.count; i++) {
    printf("%s\n", pf->buf.lines[i]);
  }
}

static void print_usage(const char* prog) {
  fprintf(stderr, "Usage: %s -p <patch_file> -s <source_file>\n", prog);
}

int main(int argc, char** argv) {
  const char* patch_path = NULL;
  const char* source_path = NULL;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--patch") == 0) {
      if (i + 1 >= argc) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }
      patch_path = argv[++i];
    } else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--source") == 0) {
      if (i + 1 >= argc) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }
      source_path = argv[++i];
    } else {
      print_usage(argv[0]);
      return EXIT_FAILURE;
    }
  }

  if (!patch_path || !source_path) {
    print_usage(argv[0]);
    return EXIT_FAILURE;
  }

  size_t dsl_len = 0;
  char* dsl_src = read_entire_file(patch_path, &dsl_len);
  if (!dsl_src) {
    return EXIT_FAILURE;
  }

  PatchDoc doc;
  if (!parse_patch_dsl(dsl_src, dsl_len, &doc)) {
    free(dsl_src);
    free_patch_doc(&doc);
    return EXIT_FAILURE;
  }
  free(dsl_src);

  const FilePatch* target_patch = select_file_patch(&doc, source_path);
  if (!target_patch) {
    free_patch_doc(&doc);
    return EXIT_FAILURE;
  }

  PatchedFile result = {NULL, {NULL, 0, 0}};
  if (!apply_file_patch(target_patch, source_path, &result)) {
    free_patch_doc(&doc);
    return EXIT_FAILURE;
  }

  int ok = write_patched_file(&result);
  if (ok) {
    print_patched_file(&result);
  }

  free(result.path);
  line_buf_free(&result.buf);
  free_patch_doc(&doc);

  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}