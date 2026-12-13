#include "process.hpp"

#include <abi/process.hpp>
#include <abi/syscall.hpp>
#include <arch/x86_64/cpu.hpp>
#include <lib/elf/elf64.hpp>

#include "../core/panic.hpp"
#include "../fs/vfs.hpp"
#include "../fs/cache.hpp"
#include "../core/placement_new.hpp"
#include "../mm/heap.hpp"
#include "../mm/layout.hpp"
#include "../platform/platform.hpp"
#include "signal.hpp"
#include "uaccess.hpp"

extern "C" [[noreturn]] void enter_user(uint64_t rip, uint64_t rsp, uint64_t arg);

namespace kernel::proc {

using arch::x86_64::kMapNoExec;
using arch::x86_64::kMapWrite;
using arch::x86_64::kPageSize;
using lib::core::Result;
using lib::core::StringView;

namespace {

constinit uint64_t g_next_pid = 1;

// Все живые процессы (для job_kill и сигналов Job).
constinit sync::Spinlock g_procs_lock{sync::LockRank::ProcList, "proc.list"};
constinit Process* g_procs = nullptr;

void list_add(Process* p) {
  sync::SpinGuard guard(g_procs_lock);
  p->next_proc = g_procs;
  g_procs = p;
}

void list_remove(Process* p) {
  sync::SpinGuard guard(g_procs_lock);
  for (Process** it = &g_procs; *it != nullptr; it = &(*it)->next_proc) {
    if (*it == p) {
      *it = p->next_proc;
      return;
    }
  }
}

// FXSAVE-образ начального состояния (SDM Vol. 2A, FXSAVE, табл. 3-43):
// FCW (смещение 0) = 0x037F, MXCSR (смещение 24) = 0x1F80 — значения после
// FNINIT и по умолчанию psABI §3.2.3. Остальное нулевое (теги x87 — пусто).
uint8_t* new_fpu_image() {
  auto mem = mm::kmalloc(512);
  if (mem.is_err()) return nullptr;
  auto* image = static_cast<uint8_t*>(mem.value());
  for (int i = 0; i < 512; ++i) image[i] = 0;
  image[0] = 0x7f;
  image[1] = 0x03;
  uint32_t mxcsr = 0x1f80;
  __builtin_memcpy(image + 24, &mxcsr, sizeof mxcsr);
  return image;
}

bool load_segments(Process* p, const lib::elf::Image& img, const uint8_t* file,
                   fs::ExecutableFile* source, ProcError* failure) {
  for (uint16_t i = 0; i < img.phnum; ++i) {
    const lib::elf::Elf64Phdr& ph = img.phdrs[i];
    if (ph.p_type != lib::elf::kPtLoad || ph.p_memsz == 0) continue;
    uint64_t flags = 0;
    if ((ph.p_flags & lib::elf::kPfW) != 0) flags |= kMapWrite;
    if ((ph.p_flags & lib::elf::kPfX) == 0) flags |= kMapNoExec;
    uint64_t v0 = ph.p_vaddr & ~(kPageSize - 1);
    uint64_t v1 = (ph.p_vaddr + ph.p_memsz + kPageSize - 1) & ~(kPageSize - 1);
    for (uint64_t v = v0; v < v1;) {
      uint64_t pages = (v1 - v) / kPageSize;
      if (pages > 1024) pages = 1024;
      uint64_t seg_file_end = ph.p_vaddr + ph.p_filesz;
      uint64_t from = v < ph.p_vaddr ? ph.p_vaddr : v;
      uint64_t to = v + pages * kPageSize < seg_file_end ? v + pages * kPageSize : seg_file_end;
      // File-backed bytes are overwritten by the read below; only the partial
      // head page and the BSS tail need explicit zeroing. Avoids touching the
      // whole 206 MiB image twice.
      const bool from_file = source != nullptr && to > from;
      auto mapped = p->space.map_new_run(v, pages, flags, !from_file);
      if (mapped.is_err()) return false;
      uint64_t bytes = mapped.value().pages * kPageSize;
      auto* dst = mm::phys_to_virt<uint8_t>(mapped.value().phys);
      if (from_file) {
        const uint64_t run_end = v + bytes;
        const uint64_t file_from = from < run_end ? from : run_end;
        uint64_t file_to = to < run_end ? to : run_end;
        if (file_to < file_from) file_to = file_from;
        if (file_from > v) __builtin_memset(dst, 0, static_cast<size_t>(file_from - v));
        if (file_to < run_end)
          __builtin_memset(dst + (file_to - v), 0, static_cast<size_t>(run_end - file_to));
        if (file_to > file_from) {
          uint64_t offset = ph.p_offset + (file_from - ph.p_vaddr);
          if (source->read(offset, dst + (file_from - v), static_cast<size_t>(file_to - file_from)) != Status::Ok) {
            *failure = ProcError::IoError;
            return false;
          }
        }
      } else if (file != nullptr) {
        uint64_t seg_from = v < ph.p_vaddr ? ph.p_vaddr : v;
        uint64_t seg_to = v + bytes < seg_file_end ? v + bytes : seg_file_end;
        if (seg_to > seg_from) {
          uint64_t offset = ph.p_offset + (seg_from - ph.p_vaddr);
          __builtin_memcpy(dst + (seg_from - v), file + offset, static_cast<size_t>(seg_to - seg_from));
        }
      }
      v += bytes;
    }
  }
  return true;
}

// Первое, что делает поток процесса: встаёт в список потоков (для
// прерывания при убийстве) и отмечает свой CPU (для сброса TLB).
void register_current(Process* p) {
  sched::Thread* me = sched::current();
  __atomic_fetch_or(&p->cpus, 1ull << me->cpu, __ATOMIC_ACQ_REL);
  sync::SpinGuard guard(p->threads_lock);
  me->proc_next = p->threads;
  p->threads = me;
}

void process_main(void* arg) {
  auto* p = static_cast<Process*>(arg);
  register_current(p);
  enter_user(p->entry, kUserStackTop, p->bootstrap_handle);
}

struct ThreadStart {
  uint64_t entry, stack_top, arg;
};

// Наибольший приоритет, разрешённый Job (process.md §7, §8).
uint32_t clip_priority(ipc::Job* job, uint32_t priority) {
  uint32_t max = ipc::job_max_priority(job);
  return priority > max ? max : priority;
}

uint64_t image_pages(const lib::elf::Image& img) {
  uint64_t pages = kUserStackSize / kPageSize;
  for (uint16_t i = 0; i < img.phnum; ++i) {
    const lib::elf::Elf64Phdr& ph = img.phdrs[i];
    if (ph.p_type != lib::elf::kPtLoad || ph.p_memsz == 0) continue;
    uint64_t v0 = ph.p_vaddr & ~(kPageSize - 1);
    uint64_t v1 = (ph.p_vaddr + ph.p_memsz + kPageSize - 1) & ~(kPageSize - 1);
    pages += (v1 - v0) / kPageSize;
  }
  return pages;
}

void thread_main(void* arg) {
  ThreadStart s = *static_cast<ThreadStart*>(arg);
  mm::kfree(arg);
  register_current(current_process());
  // psABI: RSP = stack_top (как у _start); функции на C нужен переходник libc.
  enter_user(s.entry, s.stack_top, s.arg);
}

// Процесс завершается: флаг и прерывание ожиданий всех потоков. Первый код
// побеждает. Под threads_lock.
void begin_exit_locked(Process* p, int64_t code, bool killed) {
  if (p->exiting) return;
  p->exit_code = code;
  p->killed = killed;
  if (code == kExitKilled)
    kprint("proc: {} (pid {}) begin exit -1000, killed={}\n", p->name, p->pid, killed);
  __atomic_store_n(&p->exiting, true, __ATOMIC_RELEASE);
  for (sched::Thread* t = p->threads; t != nullptr; t = t->proc_next) sched::interrupt(t);
}

// Выход текущего потока; последний разбирает процесс.
[[noreturn]] void leave(int64_t thread_code) {
  Process* p = current_process();
  if (p == nullptr) panic("proc: exit from a kernel thread");
  sched::Thread* me = sched::current();
  // Сначала уйти с CR3 процесса: последний поток (возможно, на другом CPU)
  // разберёт его таблицы.
  arch::x86_64::cli();
  arch::x86_64::write_cr3(mm::kernel_root());
  uint8_t* fpu = me->fpu;
  void* obj = me->user_obj;
  sched::detach_user_context();
  bool last;
  {
    sync::SpinGuard guard(p->threads_lock);
    for (sched::Thread** it = &p->threads; *it != nullptr; it = &(*it)->proc_next) {
      if (*it == me) {
        *it = me->proc_next;
        break;
      }
    }
    last = --p->live_threads == 0;
    if (last && !p->exiting) {
      p->exit_code = thread_code;
      p->exiting = true;  // поздний request_kill — ничего не делает
    }
  }
  mm::kfree(fpu);
  if (obj != nullptr) ipc::thread_exited(obj, thread_code);
  ipc::job_thread_leave(p->job);
  if (last) {
    fs::release_process_file_locks(p);  // advisory locks are process-owned
    ipc::teardown_process(p);  // до destroy: страницы VMO не принадлежат процессу
    p->space.destroy();
    ipc::job_uncharge_memory(p->job, p->charged_pages);
    ipc::process_exited(p);  // dead, пакеты подписчикам
    list_remove(p);
    if (Process* parent = p->parent) {
      post_signal(parent, abi::process::kSigChild);
      put_process(parent);
    }
    ipc::Job* job = p->job;
    p->exited.up();
    put_process(p);  // ссылка «жизни»; дальше p не трогаем
    ipc::job_leave(job);
  }
  sched::exit_thread();
}

}  // namespace

static Result<Process*, ProcError> spawn_validated(StringView name, const lib::elf::Image& img,
    const void* elf, fs::ExecutableFile* source, int cpu, ipc::Cap* bootstrap,
    ipc::Job* job, Process* parent, uint32_t priority) {
  using R = Result<Process*, ProcError>;
  auto mem = mm::kmalloc(sizeof(Process));
  if (mem.is_err()) return R::err(ProcError::OutOfMemory);
  auto* p = static_cast<Process*>(mem.value());
  // Process содержит Semaphore и Spinlock с конструкторами — заполняем явно.
  __builtin_memset(static_cast<void*>(p), 0, sizeof(Process));
  new (&p->exited) sync::Semaphore("proc.exited", 0);
  new (&p->threads_lock) sync::Spinlock(sync::LockRank::ProcThreads, "proc.threads");
  p->pid = __atomic_fetch_add(&g_next_pid, 1, __ATOMIC_RELAXED);
  size_t n = name.size() < sizeof p->name - 1 ? name.size() : sizeof p->name - 1;
  for (size_t i = 0; i < n; ++i) p->name[i] = name[i];
  p->entry = img.entry;
  p->live_threads = 1;
  p->refs = 2;  // «жизнь» + вызывающий
  p->job = job != nullptr ? job : ipc::root_job();
  if (ipc::job_enter(p->job) != ipc::Status::Ok) {
    mm::kfree(p);
    return R::err(ProcError::NoSpace);
  }
  p->charged_pages = image_pages(img);
  if (ipc::job_charge_memory(p->job, p->charged_pages) != ipc::Status::Ok) {
    ipc::job_leave(p->job);
    mm::kfree(p);
    return R::err(ProcError::OutOfMemory);
  }

  uint8_t* fpu = new_fpu_image();
  if (fpu == nullptr || ipc::init_process(p) != ipc::Status::Ok || p->space.create().is_err()) {
    if (fpu != nullptr) mm::kfree(fpu);
    if (p->ipc.slots != nullptr) mm::kfree(p->ipc.slots);
    ipc::job_uncharge_memory(p->job, p->charged_pages);
    ipc::job_leave(p->job);
    mm::kfree(p);
    return R::err(ProcError::OutOfMemory);
  }

  ProcError failure = ProcError::OutOfMemory;
  bool ok = load_segments(p, img, static_cast<const uint8_t*>(elf), source, &failure);
  for (uint64_t v = kUserStackTop - kUserStackSize; ok && v < kUserStackTop; v += kPageSize) {
    ok = p->space.map_new(v, kMapWrite | kMapNoExec, nullptr).is_ok();
  }
  if (ok && bootstrap != nullptr) ok = ipc::install(p, bootstrap, &p->bootstrap_handle) == ipc::Status::Ok;
  uint32_t prio = clip_priority(p->job, priority != 0 ? priority : sched::kPriorityDefault);
  sched::UserContext user{p->space.root(), p, fpu, nullptr, prio, 0};
  if (ok && parent != nullptr) {
    get_process_ref(parent);
    p->parent = parent;
  }
  if (ok) list_add(p);
  auto thread = ok ? sched::spawn(p->name, &process_main, p, cpu, &user)
                   : lib::core::Result<sched::Thread*, sched::SchedError>::err(
                         sched::SchedError::OutOfMemory);
  if (thread.is_err()) {
    // Стартовую капабилити (если её уже поставили в таблицу) не уничтожаем:
    // она возвращается вызывающему отсоединённой.
    if (p->bootstrap_handle != 0) (void)p->ipc.table.remove(p->bootstrap_handle);
    if (ok) list_remove(p);
    if (p->parent != nullptr) put_process(p->parent);
    ipc::teardown_process(p);
    p->space.destroy();
    ipc::job_uncharge_memory(p->job, p->charged_pages);
    ipc::job_leave(p->job);
    mm::kfree(fpu);
    mm::kfree(p);
    return R::err(failure);
  }
  return R::ok(p);
}

Result<Process*, ProcError> spawn_process(StringView name, const void* elf, size_t size, int cpu,
                                          ipc::Cap* bootstrap, ipc::Job* job, Process* parent,
                                          uint32_t priority) {
  using R = Result<Process*, ProcError>;
  lib::elf::Image img;
  auto err = lib::elf::parse_image(elf, size, kUserImageMin, kUserStackTop - kUserStackSize, &img);
  if (err != lib::elf::Error::None) {
    kprint("proc: {}: bad ELF: {}\n", name, lib::elf::error_name(err));
    return R::err(ProcError::BadImage);
  }

  return spawn_validated(name, img, elf, nullptr, cpu, bootstrap, job, parent, priority);
}

static Result<Process*, ProcError> spawn_file(StringView name, fs::ExecutableFile& source,
    ipc::Cap* bootstrap, ipc::Job* job, Process* parent, uint32_t priority) {
  using R = Result<Process*, ProcError>;
  lib::elf::Elf64Ehdr header{};
  if (source.size() < sizeof header) return R::err(ProcError::BadImage);
  if (source.read(0, &header, sizeof header) != Status::Ok) return R::err(ProcError::IoError);
  if (header.e_phnum == 0 || header.e_phnum == lib::elf::kPnXnum ||
      header.e_phentsize != sizeof(lib::elf::Elf64Phdr)) return R::err(ProcError::BadImage);
  size_t bytes = static_cast<size_t>(header.e_phnum) * sizeof(lib::elf::Elf64Phdr);
  if (header.e_phoff > source.size() || bytes > source.size() - header.e_phoff)
    return R::err(ProcError::BadImage);
  auto memory = mm::kmalloc(bytes);
  if (memory.is_err()) return R::err(ProcError::OutOfMemory);
  auto* table = static_cast<lib::elf::Elf64Phdr*>(memory.value());
  if (source.read(header.e_phoff, table, bytes) != Status::Ok) {
    mm::kfree(table);
    return R::err(ProcError::IoError);
  }
  lib::elf::Image img;
  auto error = lib::elf::parse_program_headers(header, table, bytes, source.size(),
      kUserImageMin, kUserStackTop - kUserStackSize, &img);
  auto result = error == lib::elf::Error::None ?
      spawn_validated(name, img, nullptr, &source, sched::kAnyCpu, bootstrap, job, parent, priority) :
      R::err(ProcError::BadImage);
  mm::kfree(table);
  return result;
}

int64_t wait_process(Process* p, void (*before_free)(void*), void* ctx) {
  p->exited.down();
  if (before_free != nullptr) before_free(ctx);
  int64_t code = p->exit_code;
  put_process(p);
  return code;
}

void get_process_ref(Process* p) { __atomic_fetch_add(&p->refs, 1, __ATOMIC_RELAXED); }

void put_process(Process* p) {
  if (__atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) == 0) mm::kfree(p);
}

Process* current_process() { return static_cast<Process*>(sched::current()->process); }

void exit_current(int64_t code) {
  Process* p = current_process();
  if (p == nullptr) panic("proc: exit from a kernel thread");
  if (code != 0) kprint("proc: {} (pid {}) exit({})\n", p->name, p->pid, code);
  {
    sync::SpinGuard guard(p->threads_lock);
    begin_exit_locked(p, code, false);
  }
  leave(code);
}

void exit_current_thread(int64_t code) { leave(code); }

void request_kill(Process* p) {
  sync::SpinGuard guard(p->threads_lock);
  begin_exit_locked(p, kExitKilled, true);
}

void check_kill() {
  Process* p = current_process();
  if (p == nullptr || !__atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE)) return;
  bool report;
  {
    sync::SpinGuard guard(p->threads_lock);
    report = p->killed && !p->kill_reported;
    p->kill_reported = true;
  }
  if (report) kprint("proc: {} (pid {}) killed by kernel request\n", p->name, p->pid);
  leave(p->exit_code);
}

void kill_current(const arch::x86_64::InterruptFrame& f) {
  Process* p = current_process();
  if (p == nullptr) panic("proc: user-mode exception without a process");
  if (f.vector == arch::x86_64::kVectorPageFault) {
    kprint("proc: {} (pid {}) killed: {} at rip={X} addr={X} error={x}\n", p->name, p->pid,
           arch::x86_64::exception_name(f.vector), f.rip, arch::x86_64::read_cr2(), f.error_code);
  } else {
    kprint("proc: {} (pid {}) killed: {} at rip={X} error={x}\n", p->name, p->pid,
           arch::x86_64::exception_name(f.vector), f.rip, f.error_code);
  }
  {
    sync::SpinGuard guard(p->threads_lock);
    begin_exit_locked(p, kExitKilled, true);
    p->kill_reported = true;  // уже напечатано
  }
  leave(kExitKilled);
}

// --- потоки (process.md §4) -------------------------------------------------------------

Status sys_thread_create(uint64_t entry, uint64_t stack_top, uint64_t arg, uint64_t* out) {
  *out = 0;
  if (entry < kUserImageMin || entry >= abi::syscall::kUserTop || stack_top <= kUserImageMin ||
      stack_top > abi::syscall::kUserTop) {
    return Status::BadAddress;
  }
  if (stack_top % 16 != 0) return Status::InvalidArgs;
  Process* p = current_process();
  auto start_mem = mm::kmalloc(sizeof(ThreadStart));
  uint8_t* fpu = new_fpu_image();
  void* obj = nullptr;
  uint64_t handle = 0;
  Status s = start_mem.is_ok() && fpu != nullptr ? ipc::create_thread_obj(&obj, &handle) : Status::NoMemory;
  if (s != Status::Ok) {
    if (start_mem.is_ok()) mm::kfree(start_mem.value());
    if (fpu != nullptr) mm::kfree(fpu);
    return s;
  }
  auto* start = static_cast<ThreadStart*>(start_mem.value());
  *start = {entry, stack_top, arg};
  if (ipc::job_thread_enter(p->job) != Status::Ok) {
    mm::kfree(start);
    mm::kfree(fpu);
    (void)ipc::sys_handle_close(static_cast<uint32_t>(handle));
    ipc::thread_exited(obj, 0);
    return Status::NoSpace;  // лимит потоков Job (§7)
  }
  bool dying;
  {
    sync::SpinGuard guard(p->threads_lock);
    dying = p->exiting;
    if (!dying) ++p->live_threads;
  }
  sched::Thread* self = sched::current();
  sched::UserContext user{p->space.root(), p, fpu, obj, self->priority, self->sig_mask};
  auto t = dying ? lib::core::Result<sched::Thread*, sched::SchedError>::err(sched::SchedError::OutOfMemory)
                 : sched::spawn(p->name, &thread_main, start, sched::kAnyCpu, &user);
  if (t.is_ok()) ipc::thread_obj_attach(obj, t.value());
  if (t.is_err()) {
    if (!dying) {
      sync::SpinGuard guard(p->threads_lock);
      --p->live_threads;  // не последний: вызывающий поток жив
    }
    mm::kfree(start);
    mm::kfree(fpu);
    (void)ipc::sys_handle_close(static_cast<uint32_t>(handle));
    ipc::thread_exited(obj, 0);  // ссылка потока
    ipc::job_thread_leave(p->job);
    return dying ? Status::Interrupted : Status::NoMemory;
  }
  *out = handle;
  return Status::Ok;
}

Status sys_thread_set_fs(uint64_t base) {
  if (base >= abi::syscall::kUserTop) return Status::InvalidArgs;  // неканонический или ядро
  bool irq = (arch::x86_64::read_rflags() & arch::x86_64::kRflagsIf) != 0;
  arch::x86_64::cli();
  sched::current()->fs_base = base;
  arch::x86_64::set_fs_base(base);
  if (irq) arch::x86_64::sti();
  return Status::Ok;
}

// --- запуск процессов (process.md §2, §3) -------------------------------------------------

namespace {

namespace ap = abi::process;
// Content Shell statically links Blink and V8; its stripped image is ~200 MiB.
// Keep the old 64 MiB default for ordinary tools but allow the browser service.
constexpr uint64_t kMaxExecutable = 256ull << 20;

// Блок строк: ровно count строк, каждая с завершающим \0.
bool valid_strings(const char* b, uint32_t bytes, uint32_t count) {
  if (bytes == 0) return count == 0;
  if (b[bytes - 1] != '\0') return false;
  uint32_t n = 0;
  for (uint32_t i = 0; i < bytes; ++i) n += b[i] == '\0' ? 1 : 0;
  return n == count;
}

Status map_proc_error(ProcError e) {
  switch (e) {
    case ProcError::IoError:
      return Status::IoError;
    case ProcError::BadImage:
      return Status::InvalidArgs;
    case ProcError::NoSpace:
      return Status::NoSpace;
    case ProcError::OutOfMemory:
      break;
  }
  return Status::NoMemory;
}

}  // namespace

Status sys_process_spawn(uint64_t uargs, uint64_t* out) {
  *out = 0;
  ap::SpawnArgs a;
  if (!copy_from_user(&a, uargs, sizeof a)) return Status::BadAddress;
  bool v2 = (a.flags & ap::kSpawnStartV2) != 0;
  if (a.handle_count > (v2 ? ap::kMaxStartHandlesV2 : ap::kMaxStartHandles) || a.argc > ap::kMaxArgs || a.args_bytes > ap::kMaxArgsBytes ||
      a.envc > ap::kMaxEnv || a.env_bytes > ap::kMaxEnvBytes || a.name_len > ap::kMaxName || (a.flags & ~ap::kSpawnStartV2) != 0 ||
      a.reserved[0] != 0 || a.reserved[1] != 0 || a.priority > ap::kPriorityMax) {
    return Status::InvalidArgs;
  }
  uint32_t handles[ap::kMaxStartHandlesV2];
  ap::StartHeaderV2 hdr{};
  char name[ap::kMaxName + 1] = {};
  if (!copy_from_user(handles, reinterpret_cast<uint64_t>(a.handles), a.handle_count * sizeof(uint32_t)) ||
      !copy_from_user(hdr.roles, reinterpret_cast<uint64_t>(a.roles), a.handle_count * sizeof(uint32_t)) ||
      !copy_from_user(name, reinterpret_cast<uint64_t>(a.name), a.name_len)) {
    return Status::BadAddress;
  }
  if (a.name_len == 0) __builtin_memcpy(name, "proc", 5);

  // Стартовое сообщение: заголовок, аргументы, окружение (§2).
  uint32_t header_bytes = v2 ? sizeof hdr : sizeof(ap::StartHeader);
  uint64_t len = header_bytes + a.args_bytes + a.env_bytes;
  auto mem = mm::kmalloc(static_cast<size_t>(len));
  if (mem.is_err()) return Status::NoMemory;
  auto* msg = static_cast<char*>(mem.value());
  __builtin_memcpy(hdr.magic, ap::kStartMagic, 4);
  hdr.argc = a.argc;
  hdr.args_bytes = a.args_bytes;
  hdr.handle_count = a.handle_count;
  hdr.envc = a.envc;
  hdr.env_bytes = a.env_bytes;
  (void)ap::pack_start_header(hdr, v2, msg);
  char* args = msg + header_bytes;
  char* env = args + a.args_bytes;
  Status s = Status::Ok;
  if (!copy_from_user(args, reinterpret_cast<uint64_t>(a.args), a.args_bytes) ||
      !copy_from_user(env, reinterpret_cast<uint64_t>(a.env), a.env_bytes)) {
    s = Status::BadAddress;
  } else if (!valid_strings(args, a.args_bytes, a.argc) || !valid_strings(env, a.env_bytes, a.envc)) {
    s = Status::InvalidArgs;
  }

  ipc::Job* job = nullptr;
  if (s == Status::Ok) {
    if (a.job != 0) {
      s = ipc::get_job(a.job, abi::syscall::rights::kSpawn, &job);
    } else {
      job = current_process()->job;
      ipc::job_get(job);
    }
  }
  fs::ExecutableFile source;
  uint64_t started = platform::now_ns();
  auto cache_before = fs::cache_stats();
  if (s == Status::Ok) s = source.open(a.executable, kMaxExecutable);
  ipc::Cap *mine = nullptr, *theirs = nullptr;
  if (s == Status::Ok) s = ipc::create_channel(&mine, &theirs);
  Process* child = nullptr;
  if (s == Status::Ok) {
    uint32_t prio = a.priority != 0 ? a.priority : sched::current()->priority;
    auto result = spawn_file(StringView(name, a.name_len != 0 ? a.name_len : 4),
                             source, theirs, job, current_process(), prio);
    if (result.is_err()) {
      s = map_proc_error(result.error());
      ipc::release_detached(theirs);
    } else child = result.value();
  }
  if (source.size() > (64ull << 20)) {
    auto cache_after = fs::cache_stats();
    kprint("proc: ELF streamed {} us, reading {} us, bytes {}, IO {} us, requests {}\n",
           (platform::now_ns() - started) / 1000, source.read_ns() / 1000, source.size(),
           (cache_after.read_io_ns - cache_before.read_io_ns) / 1000,
           cache_after.read_requests - cache_before.read_requests);
  }
  if (job != nullptr) ipc::job_put(job);  // у ребёнка своя ссылка
  // Ребёнок уже запущен и ждёт сообщения; хендлы перемещаются атомарно.
  if (s == Status::Ok) {
    s = ipc::send_from_table(mine, msg, len, handles, a.handle_count);
    if (s != Status::Ok) request_kill(child);
  }
  if (mine != nullptr) ipc::close_detached(mine);
  mm::kfree(msg);
  if (s == Status::Ok) {
    uint64_t h;
    s = ipc::install_process(child, &h);
    if (s == Status::Ok) {
      *out = h;
      return Status::Ok;
    }
    request_kill(child);
  }
  if (child != nullptr) put_process(child);
  return s;
}

Status sys_process_kill(uint32_t h) {
  Process* p;
  Status s = ipc::get_process(h, abi::syscall::rights::kWrite, &p);
  if (s != Status::Ok) return s;
  {
    Process* self = current_process();
    kprint("proc: kill {} requested by {}\n", p->name,
           self != nullptr ? self->name : "kernel");
    sync::SpinGuard guard(p->threads_lock);
    begin_exit_locked(p, kExitKilled, false);  // §3.2: код -1000, не сигнал
  }
  put_process(p);
  return Status::Ok;
}

Status sys_process_info(uint32_t h, uint64_t user_out) {
  Process* p;
  Status s = ipc::get_process(h, abi::syscall::rights::kRead, &p);
  if (s != Status::Ok) return s;
  ap::ProcessInfo info{};
  info.pid = p->pid;
  bool dead = __atomic_load_n(&p->dead, __ATOMIC_ACQUIRE);
  info.state = dead ? ap::kProcessExited : ap::kProcessRunning;
  info.exit_code = dead ? p->exit_code : 0;
  put_process(p);
  return copy_to_user(user_out, &info, sizeof info) ? Status::Ok : Status::BadAddress;
}

namespace {

// Завершает процессы поддерева Job. Под g_procs_lock (можно из прерывания).
void terminate_job_locked(const ipc::Job* j, int64_t code) {
  for (Process* p = g_procs; p != nullptr; p = p->next_proc) {
    if (!ipc::job_contains(j, p->job)) continue;
    sync::SpinGuard guard(p->threads_lock);
    begin_exit_locked(p, code, false);
  }
}

}  // namespace

Status sys_job_kill(uint32_t h) {
  ipc::Job* j;
  Status s = ipc::get_job(h, abi::syscall::rights::kWrite, &j);
  if (s != Status::Ok) return s;
  {
    sync::SpinGuard guard(g_procs_lock);
    terminate_job_locked(j, kExitKilled);
  }
  ipc::job_put(j);
  return Status::Ok;
}

Status sys_console_set_foreground(uint32_t con, uint32_t job) {
  Status s = ipc::get_console(con, abi::syscall::rights::kWrite);
  if (s != Status::Ok) return s;
  ipc::Job* j;
  s = ipc::get_job(job, abi::syscall::rights::kWrite, &j);
  if (s != Status::Ok) return s;
  s = ipc::set_foreground(j);
  ipc::job_put(j);
  return s;
}

void signal_foreground(uint32_t signo) {
  // Interrupt (Ctrl-C) или Quit (Ctrl-\) всем процессам переднего Job (§5.1).
  ipc::with_foreground(
      [](ipc::Job* j, void* ctx) {
        uint32_t s = *static_cast<uint32_t*>(ctx);
        sync::SpinGuard guard(g_procs_lock);
        for (Process* p = g_procs; p != nullptr; p = p->next_proc) {
          if (ipc::job_contains(j, p->job)) post_signal(p, s);
        }
      },
      &signo);
}

void alarm_tick(uint64_t now) {
  sync::SpinGuard guard(g_procs_lock);
  for (Process* p = g_procs; p != nullptr; p = p->next_proc) {
    uint64_t at = __atomic_load_n(&p->alarm_ns, __ATOMIC_ACQUIRE);
    if (at == 0 || now < at) continue;
    if (__atomic_compare_exchange_n(&p->alarm_ns, &at, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      post_signal(p, abi::process::kSigAlarm);
    }
  }
}

Status sys_job_set_limits(uint32_t h, uint64_t user_limits) {
  ap::JobLimits l;
  if (!copy_from_user(&l, user_limits, sizeof l)) return Status::BadAddress;
  if (l.reserved[0] != 0 || l.reserved[1] != 0 || l.max_priority > ap::kPriorityMax ||
      l.handles_per_process > abi::syscall::kMaxHandles) {
    return Status::InvalidArgs;
  }
  ipc::Job* j;
  Status s = ipc::get_job(h, abi::syscall::rights::kWrite, &j);
  if (s != Status::Ok) return s;
  ipc::job_set_limits(j, l);
  // cpu_ns мог уже быть превышен.
  if (ipc::Job* over = ipc::job_charge_cpu(j, 0)) {
    sync::SpinGuard guard(g_procs_lock);
    terminate_job_locked(over, kExitKilled);
  }
  ipc::job_put(j);
  return Status::Ok;
}

Status sys_thread_set_priority(uint32_t h, uint64_t priority) {
  if (priority < ap::kPriorityMin || priority > ap::kPriorityMax) return Status::InvalidArgs;
  return ipc::thread_set_priority(h, clip_priority(current_process()->job, static_cast<uint32_t>(priority)));
}

Status sys_thread_priority(uint64_t priority,uint64_t* out) {
  *out=0;
  if (priority>ap::kPriorityMax) return Status::InvalidArgs;
  auto* thread=sched::current();
  if (priority) sched::set_priority(thread,clip_priority(current_process()->job,static_cast<uint32_t>(priority)));
  *out=sched::get_priority(thread);
  return Status::Ok;
}

void init_accounting() {
  sched::set_cpu_charge_hook([](sched::Thread* t, uint64_t ns) {
    auto* p = static_cast<Process*>(t->process);
    __atomic_fetch_add(&t->cpu_ns, ns, __ATOMIC_RELAXED);
    __atomic_fetch_add(&p->cpu_ns, ns, __ATOMIC_RELAXED);
    if (ipc::Job* over = ipc::job_charge_cpu(p->job, ns)) {
      sync::SpinGuard guard(g_procs_lock);
      terminate_job_locked(over, kExitKilled);  // лимит cpu_ns: job_kill (§7)
    }
  });
}

}  // namespace kernel::proc
