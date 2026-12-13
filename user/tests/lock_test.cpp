#include <charm/libc.h>
#include <charm/sys.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

namespace {
constexpr char kFile[] = "/data/pulse/advisory-lock-test.data";
constexpr char kOtherFile[] = "/data/pulse/advisory-lock-test.other";
constexpr char kRaceFile[] = "/data/pulse/advisory-lock-close-race.data";
constexpr char kClosedMarker[] = "/data/pulse/advisory-lock-closed.marker";

int lock_file(int fd, short type, off_t start = 0, off_t length = 0) {
  struct flock lock{};
  lock.l_type = type;
  lock.l_whence = SEEK_SET;
  lock.l_start = start;
  lock.l_len = length;
  return fcntl(fd, F_SETLK, &lock);
}

int child(const char* mode) {
  const char* path = strcmp(mode, "other-file") == 0 ? kOtherFile :
                     strcmp(mode, "race-writer") == 0 ? kRaceFile : kFile;
  int fd = open(path, O_CREAT | O_RDWR, 0600);
  if (fd < 0) return 20;
  if (strcmp(mode, "exit-holder") == 0) {
    if (lock_file(fd, F_WRLCK) != 0) return 21;
    printf("LOCKTEST child=exit-holder acquired; leaving fd open\n");
    return 0;
  }
  if (strcmp(mode, "close-holder") == 0) {
    if (lock_file(fd, F_WRLCK) != 0) return 22;
    if (close(fd) != 0) return 23;
    int marker = open(kClosedMarker, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (marker < 0 || write(marker, "closed", 6) != 6 || close(marker) != 0) return 24;
    printf("LOCKTEST child=close-holder closed descriptor; still alive\n");
    sleep(3);
    return 0;
  }
  const short type = strcmp(mode, "read-holder") == 0 ? F_RDLCK : F_WRLCK;
  const int result = lock_file(fd, type);
  const int saved_errno = errno;
  if (strcmp(mode, "expect-block") == 0 || strcmp(mode, "expect-write-block") == 0) {
    const bool blocked = result == -1 && saved_errno == EAGAIN;
    if (result == 0) (void)close(fd);
    else (void)close(fd);
    return blocked ? 0 : 25;
  }
  if (result != 0) {
    (void)close(fd);
    return 26;
  }
  return close(fd) == 0 ? 0 : 27;
}

bool fsync_component_tests() {
  if ((mkdir("/data", 0700) != 0 && errno != EEXIST) ||
      (mkdir("/data/pulse", 0700) != 0 && errno != EEXIST) ||
      (mkdir("/data/pulse/fsync-dir", 0700) != 0 && errno != EEXIST))
    return false;
  int dir = open("/data/pulse/fsync-dir", O_RDONLY | O_DIRECTORY);
  if (dir < 0) return false;
  if (fsync(dir) != 0) { (void)close(dir); return false; }
  printf("LOCKTEST_PASS directory-fsync\n");

  constexpr char old_path[] = "/data/pulse/fsync-dir/old-name";
  constexpr char new_path[] = "/data/pulse/fsync-dir/new-name";
  (void)unlink(old_path);
  (void)unlink(new_path);
  int file = open(old_path, O_CREAT | O_TRUNC | O_RDWR, 0600);
  constexpr char contents[] = "sync-after-rename";
  if (file < 0 || write(file, contents, sizeof(contents)) != sizeof(contents) ||
      fsync(file) != 0 || close(file) != 0) {
    if (file >= 0) (void)close(file);
    (void)close(dir);
    return false;
  }
  printf("LOCKTEST_PASS regular-file-fsync\n");
  if (rename(old_path, new_path) != 0 || fsync(dir) != 0) {
    (void)close(dir);
    return false;
  }
  file = open(new_path, O_RDONLY);
  char observed[sizeof(contents)]{};
  const ssize_t n = file >= 0 ? read(file, observed, sizeof(observed)) : -1;
  if (file >= 0) (void)close(file);
  if (n != sizeof(contents) || memcmp(observed, contents, sizeof(contents)) != 0) {
    (void)close(dir);
    return false;
  }
  printf("LOCKTEST_PASS directory-fsync-after-rename-and-readback\n");
  errno = 0;
  if (fsync(-1) != -1 || errno != EBADF) { (void)close(dir); return false; }
  printf("LOCKTEST_PASS invalid-fsync-fd-ebadf\n");
  return close(dir) == 0;
}

void stay_alive() {
  for (;;) sleep(60);
}

int fail(const char* what) {
  printf("LOCKTEST_FAIL %s errno=%d\n", what, errno);
  stay_alive();
  return 1;
}

int spawn_child(const char* mode) {
  char arg0[] = "lock_test";
  char arg1[32]{};
  const size_t n = strnlen(mode, sizeof arg1 - 1);
  memcpy(arg1, mode, n);
  char* argv[] = {arg0, arg1, nullptr};
  struct charm_spawn_opts options{};
  options.give = CHARM_GIVE_ROOT;
  const int64_t process = charm_spawn("/bin/lock_test", argv, nullptr, &options);
  if (process < 0) return -errno;
  int64_t code = -999;
  const int waited = charm_wait(static_cast<uint32_t>(process), &code);
  (void)charm::handle_close(static_cast<uint32_t>(process));
  if (waited != 0) return -1000 - waited;
  return static_cast<int>(code);
}

bool pass_child(const char* mode, const char* label) {
  const int code = spawn_child(mode);
  if (code == 0) {
    printf("LOCKTEST_PASS %s\n", label);
    return true;
  }
  printf("LOCKTEST_FAIL %s child=%d errno=%d\n", label, code, errno);
  return false;
}


struct CloseLockRace {
  int fd;
  volatile uint32_t start;
  int lock_result;
  int lock_errno;
};

void* race_lock_against_close(void* opaque) {
  auto* race = static_cast<CloseLockRace*>(opaque);
  while (__atomic_load_n(&race->start, __ATOMIC_ACQUIRE) == 0) __asm__ volatile("pause");
  race->lock_result = lock_file(race->fd, F_WRLCK);
  race->lock_errno = errno;
  return nullptr;
}

bool close_lock_race_stress() {
  constexpr int kIterations = 128;
  (void)unlink(kRaceFile);
  for (int i = 0; i < kIterations; ++i) {
    const int fd = open(kRaceFile, O_CREAT | O_RDWR, 0600);
    if (fd < 0) return false;
    CloseLockRace race{fd, 0, -2, 0};
    pthread_t thread{};
    if (pthread_create(&thread, nullptr, &race_lock_against_close, &race) != 0) {
      (void)close(fd);
      return false;
    }
    __atomic_store_n(&race.start, 1, __ATOMIC_RELEASE);
    const int close_result = close(fd);
    void* thread_result = nullptr;
    const int join_result = pthread_join(thread, &thread_result);
    if (close_result != 0 || join_result != 0 || thread_result != nullptr) return false;
    // With the current descriptor number still unreused in this process, the
    // only valid outcomes are lock-before-close (success) or close-before-lock
    // (EBADF). Any other status indicates a conflict/authority regression.
    if (race.lock_result != 0 && !(race.lock_result == -1 && race.lock_errno == EBADF)) return false;
    // A separate process must always acquire after close has completed and the
    // racing thread has joined. This detects a lock published after close.
    if (spawn_child("race-writer") != 0) return false;
  }
  printf("LOCKTEST_PASS close-lock-race-stress iterations=%d scope=bounded-stress\n", kIterations);
  return true;
}

bool wait_for_marker() {
  for (int attempt = 0; attempt < 200; ++attempt) {
    int fd = open(kClosedMarker, O_RDONLY);
    if (fd >= 0) {
      char data[8]{};
      const ssize_t n = read(fd, data, sizeof data);
      (void)close(fd);
      if (n == 6 && memcmp(data, "closed", 6) == 0) return true;
    }
    sleep(1);
  }
  return false;
}
}  // namespace

extern "C" int main(int argc, char** argv) {
  if (argc > 1) return child(argv[1]);
  if (charm_root() == 0) return fail("no-root-capability");
  if (!fsync_component_tests()) return fail("file-and-directory-fsync");
  (void)unlink(kClosedMarker);
  int fd = open(kFile, O_CREAT | O_TRUNC | O_RDWR, 0600);
  int other = open(kOtherFile, O_CREAT | O_TRUNC | O_RDWR, 0600);
  if (fd < 0 || other < 0) return fail("create-files");

  if (lock_file(fd, F_WRLCK) != 0) return fail("initial-wr-lock");
  if (!pass_child("expect-block", "second-process-wr-refused")) return fail("conflict");
  (void)lock_file(fd, F_UNLCK);
  if (!pass_child("writer", "unlock-allows-second-process")) return fail("unlock-reacquire");

  if (lock_file(fd, F_RDLCK) != 0) return fail("read-lock");
  if (!pass_child("expect-block", "read-vs-write-conflict")) return fail("read-write-conflict");
  if (!pass_child("read-holder", "read-vs-read-shares")) return fail("read-share");
  (void)lock_file(fd, F_UNLCK);
  if (lock_file(fd, F_WRLCK) != 0) return fail("write-lock-again");
  if (!pass_child("expect-block", "write-vs-read-conflict")) return fail("write-read-conflict");
  (void)lock_file(fd, F_UNLCK);

  if (lock_file(fd, F_WRLCK) != 0 || !pass_child("other-file", "different-file-independent"))
    return fail("different-file");
  (void)lock_file(fd, F_UNLCK);

  if (lock_file(fd, F_WRLCK) != 0) return fail("dup-close-lock");
  int duplicate = dup(fd);
  if (duplicate < 0 || close(duplicate) != 0) return fail("dup-close");
  if (!pass_child("writer", "closing-duplicate-releases-process-lock")) return fail("dup-release");

  if (lock_file(fd, F_WRLCK) != 0) return fail("reopen-lock");
  int reopened = open(kFile, O_RDWR);
  if (reopened < 0 || lock_file(reopened, F_WRLCK) != 0) return fail("same-process-reopen");
  if (close(reopened) != 0) return fail("reopen-close");
  if (!pass_child("writer", "closing-reopened-fd-releases-lock")) return fail("reopen-release");

  char holder_arg0[] = "lock_test";
  char holder_arg1[] = "close-holder";
  char* holder_argv[] = {holder_arg0, holder_arg1, nullptr};
  struct charm_spawn_opts holder_options{};
  holder_options.give = CHARM_GIVE_ROOT;
  const int64_t holder = charm_spawn("/bin/lock_test", holder_argv, nullptr, &holder_options);
  if (holder < 0) return fail("spawn-close-holder");
  if (!wait_for_marker()) return fail("close-marker");
  if (lock_file(fd, F_WRLCK) != 0) return fail("lock-not-released-on-close");
  (void)lock_file(fd, F_UNLCK);
  int64_t child_code = -1;
  if (charm_wait(static_cast<uint32_t>(holder), &child_code) != 0 || child_code != 0)
    return fail("close-holder-exit");
  (void)charm::handle_close(static_cast<uint32_t>(holder));
  printf("LOCKTEST_PASS close-releases-while-owner-process-alive\n");

  if (spawn_child("exit-holder") != 0) return fail("spawn-exit-holder");
  if (lock_file(fd, F_WRLCK) != 0) return fail("exit-did-not-release-lock");
  (void)lock_file(fd, F_UNLCK);
  printf("LOCKTEST_PASS process-exit-releases-lock\n");

  struct flock range{};
  range.l_type = F_WRLCK; range.l_whence = SEEK_SET; range.l_start = 1; range.l_len = 1;
  errno = 0;
  if (fcntl(fd, F_SETLK, &range) != -1 || errno != ENOTSUP) return fail("range-not-rejected");
  errno = 0;
  if (fcntl(fd, F_SETLKW, &range) != -1 || errno != ENOTSUP) return fail("blocking-command-not-rejected");
  struct flock whole{};
  whole.l_type = F_WRLCK; whole.l_whence = SEEK_SET;
  errno = 0;
  if (fcntl(fd, F_GETLK, &whole) != -1 || errno != ENOTSUP) return fail("getlk-not-rejected");
  printf("LOCKTEST_PASS unsupported-range-and-commands-rejected\n");
  int read_only = open(kFile, O_RDONLY);
  struct flock write_lock{};
  write_lock.l_type = F_WRLCK; write_lock.l_whence = SEEK_SET;
  errno = 0;
  if (read_only < 0 || fcntl(read_only, F_SETLK, &write_lock) != -1 || errno != EACCES ||
      close(read_only) != 0) return fail("write-lock-changed-open-rights");
  printf("LOCKTEST_PASS read-only-descriptor-cannot-acquire-write-lock\n");
  int dirfd = open("/data/pulse/fsync-dir", O_RDONLY | O_DIRECTORY);
  if (dirfd < 0) return fail("open-directory-for-lock-test");
  errno = 0;
  if (fcntl(-1, F_SETLK, &range) != -1 || errno != EBADF) return fail("invalid-lock-fd-not-ebadf");
  errno = 0;
  if (fcntl(dirfd, F_SETLK, &range) != -1 || errno != EBADF) return fail("directory-lock-not-rejected");
  if (close(dirfd) != 0) return fail("close-directory-lock-test");
  printf("LOCKTEST_PASS invalid-fd-and-directory-lock-rejected\n");

  if (!close_lock_race_stress()) return fail("close-lock-race-stress");
  printf("LOCKTEST_PASS close-before-lock-stale-handle-ebadf\n");
  int stale_fd = open(kRaceFile, O_RDONLY);
  if (stale_fd < 0 || close(stale_fd) != 0) return fail("close-before-lock-setup");
  errno = 0;
  if (lock_file(stale_fd, F_WRLCK) != -1 || errno != EBADF) return fail("close-before-lock-not-ebadf");
  if (spawn_child("race-writer") != 0) return fail("close-before-lock-left-record");
  if (close(fd) != 0 || close(other) != 0) return fail("final-close");
  printf("LOCKTEST_PASS all-cases\n");
  stay_alive();
  return 0;
}
