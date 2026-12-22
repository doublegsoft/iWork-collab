#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>

// 判断字符串是否以指定后缀结尾
static int ends_with(const char* str, const char* suffix) {
  if (!str || !suffix) {
    return 0;
  }
  size_t str_len = strlen(str);
  size_t suffix_len = strlen(suffix);
  if (suffix_len > str_len) {
    return 0;
  }
  return strcmp(str + str_len - suffix_len, suffix) == 0;
}

// 递归创建目录 (mkdir -p)
static void mkdir_p(const char* dir_path) {
  if (!dir_path || dir_path[0] == '\0') {
    return;
  }

  char tmp[PATH_MAX];
  char* p = NULL;
  size_t len;

  int written = snprintf(tmp, sizeof(tmp), "%s", dir_path);
  if (written < 0 || (size_t)written >= sizeof(tmp)) {
    return;
  }

  len = strlen(tmp);
  if (len > 1 && tmp[len - 1] == '/') {
    tmp[len - 1] = '\0';
  }
  for (p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(tmp, 0755);
      *p = '/';
    }
  }
  mkdir(tmp, 0755);
}

// 拷贝文件
static int copy_file(const char* src, const char* dst) {
  FILE* in = fopen(src, "rb");
  if (!in) {
    return -1;
  }

  // 确保目标所在目录存在
  char dst_dir[PATH_MAX];
  int written = snprintf(dst_dir, sizeof(dst_dir), "%s", dst);
  if (written < 0 || (size_t)written >= sizeof(dst_dir)) {
    fclose(in);
    return -1;
  }

  char* last_slash = strrchr(dst_dir, '/');
  if (last_slash) {
    *last_slash = '\0';
    mkdir_p(dst_dir);
  }

  FILE* out = fopen(dst, "wb");
  if (!out) {
    fclose(in);
    return -1;
  }

  char buf[8192];
  size_t n;
  int err = 0;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      err = -1;
      break;
    }
  }
  if (ferror(in)) {
    err = -1;
  }

  fclose(in);
  fclose(out);
  return err;
}

static void print_copied(const char* tag, const char* dst_path) {
  char resolved_dst[PATH_MAX];
  if (realpath(dst_path, resolved_dst)) {
    printf("[%s] %s\n", tag, resolved_dst);
  } else {
    printf("[%s] %s\n", tag, dst_path);
  }
}

// 解析时间参数，支持时间戳或 "YYYY-MM-DD HH:MM:SS"
static time_t parse_time_arg(const char* str) {
  struct tm tm_buf;
  memset(&tm_buf, 0, sizeof(struct tm));

  // 尝试按秒级时间戳解析
  char* endptr;
  long val = strtol(str, &endptr, 10);
  if (*endptr == '\0' && val > 0) {
    return (time_t)val;
  }

  // 尝试按日期时间格式解析
  if (sscanf(str, "%d-%d-%d %d:%d:%d",
             &tm_buf.tm_year, &tm_buf.tm_mon, &tm_buf.tm_mday,
             &tm_buf.tm_hour, &tm_buf.tm_min, &tm_buf.tm_sec) >= 3) {
    tm_buf.tm_year -= 1900;
    tm_buf.tm_mon -= 1;
    tm_buf.tm_isdst = -1;
    return mktime(&tm_buf);
  }

  return (time_t)-1;
}

// 拷贝 src/main/resources 下的资源文件到输出目录
static void handle_matched_resource(const char* res_path, const char* dest_dir) {
  const char* res_tag = "/src/main/resources/";
  const char* hit = strstr(res_path, res_tag);
  if (!hit) {
    return;
  }

  const char* rel_path = hit + strlen(res_tag);
  if (*rel_path == '\0') {
    return;
  }

  char dst_res_path[PATH_MAX];
  int written = snprintf(dst_res_path, sizeof(dst_res_path), "%s/%s", dest_dir, rel_path);
  if (written < 0 || (size_t)written >= sizeof(dst_res_path)) {
    return;
  }

  if (copy_file(res_path, dst_res_path) == 0) {
    print_copied("RESOURCE COPIED", dst_res_path);
  }
}

// 提取类文件并拷贝（自动兼容单模块与多模块 Maven 项目）
static void handle_matched_java(const char* java_path, const char* dest_dir) {
  // 查找 Maven 约定源码目录
  const char* main_tag = "/src/main/java/";
  const char* test_tag = "/src/test/java/";
  const char* tag_pos = strstr(java_path, main_tag);
  const char* hit = NULL;
  const char* target_base = "target/classes/";

  if (tag_pos) {
    hit = tag_pos + strlen(main_tag);
  } else {
    tag_pos = strstr(java_path, test_tag);
    if (tag_pos) {
      hit = tag_pos + strlen(test_tag);
      target_base = "target/test-classes/";
    } else {
      return; // 非标准 maven 路径，跳过
    }
  }

  // 提取当前子模块根目录（即 /src/main/java/ 之前的路径）
  char module_root[PATH_MAX] = {0};
  size_t mod_len = (size_t)(tag_pos - java_path);
  if (mod_len >= sizeof(module_root)) {
    return;
  }
  snprintf(module_root, sizeof(module_root), "%.*s", (int)mod_len, java_path);

  // 分离包路径与类名
  char rel_pkg_dir[PATH_MAX] = {0};
  char class_prefix[256] = {0};
  const char* last_slash = strrchr(hit, '/');

  if (last_slash) {
    size_t pkg_len = (size_t)(last_slash - hit);
    if (pkg_len >= sizeof(rel_pkg_dir)) {
      return;
    }
    snprintf(rel_pkg_dir, sizeof(rel_pkg_dir), "%.*s", (int)pkg_len, hit);

    const char* filename = last_slash + 1;
    const char* dot = strrchr(filename, '.');
    if (dot) {
      size_t cls_len = (size_t)(dot - filename);
      if (cls_len >= sizeof(class_prefix)) {
        return;
      }
      snprintf(class_prefix, sizeof(class_prefix), "%.*s", (int)cls_len, filename);
    }
  } else {
    const char* dot = strrchr(hit, '.');
    if (dot) {
      size_t cls_len = (size_t)(dot - hit);
      if (cls_len >= sizeof(class_prefix)) {
        return;
      }
      snprintf(class_prefix, sizeof(class_prefix), "%.*s", (int)cls_len, hit);
    }
  }

  // 构造对应模块 target 下 class 文件所在的目录
  char target_dir[PATH_MAX];
  int written;
  if (rel_pkg_dir[0] != '\0') {
    written = snprintf(target_dir, sizeof(target_dir), "%s/%s%s", module_root, target_base, rel_pkg_dir);
  } else {
    written = snprintf(target_dir, sizeof(target_dir), "%s/%s", module_root, target_base);
  }
  if (written < 0 || (size_t)written >= sizeof(target_dir)) {
    return;
  }

  DIR* dir = opendir(target_dir);
  if (!dir) {
    return;
  }

  // 扫描包括 ClassName.class 及 ClassName$Inner.class
  struct dirent* entry;
  size_t prefix_len = strlen(class_prefix);

  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
      continue;
    }

    char src_class_path[PATH_MAX];
    written = snprintf(src_class_path, sizeof(src_class_path), "%s/%s", target_dir, entry->d_name);
    if (written < 0 || (size_t)written >= sizeof(src_class_path)) {
      continue;
    }

    // 使用标准 stat 代替非标准的 d_type，保证可移植性
    struct stat file_st;
    if (stat(src_class_path, &file_st) != 0 || !S_ISREG(file_st.st_mode)) {
      continue;
    }

    if (strncmp(entry->d_name, class_prefix, prefix_len) == 0) {
      char next_char = entry->d_name[prefix_len];
      if ((next_char == '.' || next_char == '$') && ends_with(entry->d_name, ".class")) {
        char dst_class_path[PATH_MAX];
        if (rel_pkg_dir[0] != '\0') {
          written = snprintf(dst_class_path, sizeof(dst_class_path), "%s/%s/%s", dest_dir, rel_pkg_dir, entry->d_name);
        } else {
          written = snprintf(dst_class_path, sizeof(dst_class_path), "%s/%s", dest_dir, entry->d_name);
        }
        if (written < 0 || (size_t)written >= sizeof(dst_class_path)) {
          continue;
        }

        if (copy_file(src_class_path, dst_class_path) == 0) {
          print_copied("CLASS COPIED", dst_class_path);
        }
      }
    }
  }
  closedir(dir);
}

// 递归遍历项目源码
static void scan_directory(const char* current_path, time_t threshold, const char* dest_dir) {
  DIR* dir = opendir(current_path);
  if (!dir) {
    return;
  }

  struct dirent* entry;
  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
      continue;
    }

    char full_path[PATH_MAX];
    int written = snprintf(full_path, sizeof(full_path), "%s/%s", current_path, entry->d_name);
    if (written < 0 || (size_t)written >= sizeof(full_path)) {
      continue;
    }

    // 过滤构建输出目录、VCS 目录以及目标输出目录本身
    if (strcmp(entry->d_name, "target") == 0 ||
        strcmp(entry->d_name, ".git") == 0 ||
        strcmp(full_path, dest_dir) == 0) {
      continue;
    }

    struct stat st;
    if (stat(full_path, &st) == -1) {
      continue;
    }

    if (S_ISDIR(st.st_mode)) {
      scan_directory(full_path, threshold, dest_dir);
    } else if (S_ISREG(st.st_mode)) {
      if (st.st_mtime <= threshold) {
        continue;
      }

      if (strstr(full_path, "/src/main/resources/") != NULL) {
        handle_matched_resource(full_path, dest_dir);
      } else {
        const char* ext = strrchr(entry->d_name, '.');
        if (ext && strcmp(ext, ".java") == 0) {
          handle_matched_java(full_path, dest_dir);
        }
      }
    }
  }
  closedir(dir);
}

int main(int argc, char* argv[]) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <time_param> [target_output_dir] [project_root]\n", argv[0]);
    fprintf(stderr, "Example:\n");
    fprintf(stderr, "  %s \"2023-10-01 12:00:00\"\n", argv[0]);
    fprintf(stderr, "  %s 1696132800 ./output_classes /path/to/maven_project\n", argv[0]);
    return 1;
  }

  time_t threshold = parse_time_arg(argv[1]);
  if (threshold == (time_t)-1) {
    fprintf(stderr, "Error: Invalid time format. Use timestamp or 'YYYY-MM-DD HH:MM:SS'.\n");
    return 1;
  }

  const char* dest_dir = (argc >= 3) ? argv[2] : "./output_classes";
  const char* proj_root = (argc >= 4) ? argv[3] : ".";

  char abs_proj_root[PATH_MAX];
  char abs_dest_dir[PATH_MAX];

  mkdir_p(dest_dir);

  if (!realpath(proj_root, abs_proj_root)) {
    perror("Project root path error");
    return 1;
  }
  if (!realpath(dest_dir, abs_dest_dir)) {
    perror("Destination directory error");
    return 1;
  }

  printf("Scanning Maven Project : %s\n", abs_proj_root);
  printf("Modified After         : %s", ctime(&threshold));
  printf("Target Output Directory: %s\n", abs_dest_dir);
  printf("------------------------------------------------------------------\n");

  scan_directory(abs_proj_root, threshold, abs_dest_dir);

  printf("------------------------------------------------------------------\n");
  printf("Done.\n");

  return 0;
}