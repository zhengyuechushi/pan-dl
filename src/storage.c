#include "storage.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define STORAGE_M2_VIEW "/mnt/ext1"
#define STORAGE_M2_ORIG "/mnt/original_m2"

/* path 等于 prefix，或以 prefix + '/' 开头。 */
static int
prefix_dir(const char *path, const char *prefix) {
  size_t n = strlen(prefix);

  return !strncmp(path, prefix, n) && (path[n] == 0 || path[n] == '/');
}

int
storage_m2_available(void) {
  struct stat st;

  return stat(STORAGE_M2_ORIG, &st) == 0 && S_ISDIR(st.st_mode);
}

int
storage_is_m2_dir(const char *path) {
  if(!path || path[0] != '/') {
    return 0;
  }
  return prefix_dir(path, STORAGE_M2_VIEW) ||
         prefix_dir(path, STORAGE_M2_ORIG);
}

const char *
storage_io(const char *path, char *buf, size_t cap) {
  int n;

  if(!path || !path[0] || !buf || !cap) {
    return path;
  }
  if(prefix_dir(path, STORAGE_M2_VIEW) && storage_m2_available()) {
    n = snprintf(buf, cap, "%s%s", STORAGE_M2_ORIG,
                 path + strlen(STORAGE_M2_VIEW));
    if(n > 0 && (size_t)n < cap) {
      return buf;
    }
  }
  return path;
}

int
storage_is_safe(const char *dir) {
  if(!dir || dir[0] != '/') {
    return 0;
  }
  if(prefix_dir(dir, "/data")) {
    return 1;
  }
  if(storage_is_m2_dir(dir)) {
    return storage_m2_available();
  }
  return 0;
}

int
storage_dir_ready(const char *dir) {
  char root[64];
  size_t n = 0;
  DIR *d;

  if(!dir || dir[0] != '/') {
    return 0;
  }
  if(prefix_dir(dir, "/data")) {
    snprintf(root, sizeof(root), "/data");
  } else if(storage_is_m2_dir(dir)) {
    if(!storage_m2_available()) {
      return 0;
    }
    snprintf(root, sizeof(root), "%s", STORAGE_M2_ORIG);
  } else if(prefix_dir(dir, "/mnt")) {
    /* /mnt/usb0/xxx -> /mnt/usb0；/mnt/usb0 自身就是根。 */
    const char *p = dir + 5;
    const char *slash;

    if(dir[4] != '/' || !*p) {
      return 0;
    }
    slash = strchr(p, '/');
    n = slash ? (size_t)(slash - p) : strlen(p);
    if(n == 0 || 5 + n >= sizeof(root)) {
      return 0;
    }
    memcpy(root, "/mnt/", 5);
    memcpy(root + 5, p, n);
    root[5 + n] = 0;
  } else {
    if(strlen(dir) >= sizeof(root)) {
      return 0;
    }
    snprintf(root, sizeof(root), "%s", dir);
  }
  d = opendir(root);
  if(!d) {
    return 0;
  }
  closedir(d);
  return 1;
}
