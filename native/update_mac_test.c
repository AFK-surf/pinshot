#include <stdint.h>

#ifdef __APPLE__
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int32_t ps_mac_atomic_swap_app(const char *app_path, const char *fresh_path, const char *backup_path);

static int write_text(const char *path, const char *text) {
  FILE *f = fopen(path, "wb");
  if (!f) return -1;
  size_t len = strlen(text);
  int ok = (fwrite(text, 1, len, f) == len) ? 0 : -1;
  if (fclose(f) != 0) return -1;
  return ok;
}

static int file_equals(const char *path, const char *expected) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  char buf[64];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  return strcmp(buf, expected) == 0;
}

static int dir_inode(const char *path, ino_t *out) {
  struct stat st;
  if (lstat(path, &st) != 0) return -1;
  *out = st.st_ino;
  return 0;
}

static int join_path(char *dst, size_t cap, const char *a, const char *b) {
  int n = snprintf(dst, cap, "%s/%s", a, b);
  return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

int ps_test_update_mac_swap(void) {
  char root[] = "/tmp/pinshot-swap-test-XXXXXX";
  if (!mkdtemp(root)) return 1;

  int rc = 1;
  char app[1024], staging[1024], fresh[1024], backup[1024];
  char app_ver[1024], fresh_ver[1024];
  char missing[1024], missing_app[1024], not_dir[1024];
  ino_t old_ino = 0, new_ino = 0, got_app_ino = 0, got_fresh_ino = 0;

  if (join_path(app, sizeof(app), root, "PinShot.app") != 0 ||
      join_path(staging, sizeof(staging), root, ".PinShot-update") != 0 ||
      join_path(fresh, sizeof(fresh), staging, "PinShot.app") != 0 ||
      join_path(backup, sizeof(backup), staging, "PinShot-old.app") != 0 ||
      join_path(app_ver, sizeof(app_ver), app, "version.txt") != 0 ||
      join_path(fresh_ver, sizeof(fresh_ver), fresh, "version.txt") != 0 ||
      join_path(missing, sizeof(missing), staging, "DoesNotExist.app") != 0 ||
      join_path(missing_app, sizeof(missing_app), root, "Missing.app") != 0 ||
      join_path(not_dir, sizeof(not_dir), staging, "not-a-dir") != 0) {
    goto cleanup;
  }

  if (mkdir(app, 0755) != 0 || mkdir(staging, 0755) != 0 || mkdir(fresh, 0755) != 0) goto cleanup;
  if (write_text(app_ver, "old") != 0 || write_text(fresh_ver, "new") != 0) goto cleanup;
  if (dir_inode(app, &old_ino) != 0 || dir_inode(fresh, &new_ino) != 0 || old_ino == new_ino) goto cleanup;

  // 1. Valid same-volume atomic swap: contents and inodes must exchange cleanly.
  if (ps_mac_atomic_swap_app(app, fresh, backup) != 1 ||
      !file_equals(app_ver, "new") || !file_equals(fresh_ver, "old") ||
      dir_inode(app, &got_app_ino) != 0 || dir_inode(fresh, &got_fresh_ino) != 0 ||
      got_app_ino != new_ino || got_fresh_ino != old_ino) {
    fprintf(stderr, "FAIL: valid atomic RENAME_SWAP did not exchange contents and inodes\n");
    goto cleanup;
  }

  // 2. Missing fresh path: must fail and leave app intact.
  if (ps_mac_atomic_swap_app(app, missing, backup) != 0 ||
      !file_equals(app_ver, "new") || dir_inode(app, &got_app_ino) != 0 || got_app_ino != new_ino) {
    fprintf(stderr, "FAIL: missing fresh path did not preserve app\n");
    goto cleanup;
  }

  // 3. Missing app path: must fail and leave fresh intact.
  if (ps_mac_atomic_swap_app(missing_app, fresh, backup) != 0 ||
      !file_equals(fresh_ver, "old") || dir_inode(fresh, &got_fresh_ino) != 0 || got_fresh_ino != old_ino) {
    fprintf(stderr, "FAIL: missing app path did not preserve fresh\n");
    goto cleanup;
  }

  // 4. Identical paths: must fail and leave app intact.
  if (ps_mac_atomic_swap_app(app, app, backup) != 0 ||
      !file_equals(app_ver, "new") || dir_inode(app, &got_app_ino) != 0 || got_app_ino != new_ino) {
    fprintf(stderr, "FAIL: identical paths did not preserve app\n");
    goto cleanup;
  }

  // 5. Non-directory fresh path: must fail and leave app intact.
  if (write_text(not_dir, "junk") != 0 ||
      ps_mac_atomic_swap_app(app, not_dir, backup) != 0 ||
      !file_equals(app_ver, "new") || dir_inode(app, &got_app_ino) != 0 || got_app_ino != new_ino) {
    fprintf(stderr, "FAIL: non-directory fresh path did not preserve app\n");
    goto cleanup;
  }

  // 6. NULL/empty arguments: must fail safely.
  if (ps_mac_atomic_swap_app(NULL, fresh, backup) != 0 ||
      ps_mac_atomic_swap_app(app, NULL, backup) != 0 ||
      ps_mac_atomic_swap_app("", fresh, backup) != 0 ||
      ps_mac_atomic_swap_app(app, "", backup) != 0 ||
      !file_equals(app_ver, "new")) {
    fprintf(stderr, "FAIL: NULL/empty arguments were not rejected safely\n");
    goto cleanup;
  }

  rc = 0;

cleanup:
  unlink(not_dir);
  unlink(app_ver);
  unlink(fresh_ver);
  rmdir(fresh);
  rmdir(staging);
  rmdir(app);
  rmdir(root);
  return rc;
}
#else
int ps_test_update_mac_swap(void) {
  return 0;
}
#endif
