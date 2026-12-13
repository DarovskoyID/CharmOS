#include "../acpi/acpi.hpp"
#include "../console/console.hpp"
#include "../fs/vfs.hpp"
#include "../net/socket.hpp"
#include "syscall.hpp"

#include <abi/syscall.hpp>
#include <arch/x86_64/cpu.hpp>
#include <arch/x86_64/gdt.hpp>

#include "../core/log.hpp"
#include "../ipc/ipc.hpp"
#include "../platform/platform.hpp"
#include "../platform/entropy.hpp"
#include "../mm/pmm.hpp"
#include "../smp/cpu.hpp"
#include "../sched/sched.hpp"
#include "process.hpp"
#include "signal.hpp"
#include "uaccess.hpp"

extern "C" void syscall_entry();

namespace kernel::proc {

using abi::syscall::Number;
using abi::syscall::Status;

namespace {

// Адреса MSR (SDM Vol. 4, табл. 2-2).
constexpr uint32_t kMsrStar = 0xc0000081;
constexpr uint32_t kMsrLstar = 0xc0000082;
constexpr uint32_t kMsrFmask = 0xc0000084;
constexpr uint64_t kEferSce = 1ull << 0;

// Флаги, которые SYSCALL сбрасывает на входе: TF, IF, DF, NT, AC.
constexpr uint64_t kFmask = (1ull << 8) | (1ull << 9) | (1ull << 10) | (1ull << 14) | (1ull << 18);
// Флаги, которые пользователь не может установить через возврат: IOPL, NT,
// RF, VM, VIF, VIP. IF всегда 1 (docs/abi/syscalls.md §2).
constexpr uint64_t kFlagsUserForbidden = (3ull << 12) | (1ull << 14) | (1ull << 16) |
                                         (1ull << 17) | (1ull << 19) | (1ull << 20);
constexpr uint64_t kFlagIf = 1ull << 9;

void set_result(SyscallFrame& f, Status s, uint64_t value = 0) {
  f.rax = static_cast<uint64_t>(s);
  f.rdx = value;
}

void sys_debug_write(SyscallFrame& f) {
  uint64_t len = f.rsi;
  if (len > abi::syscall::kDebugWriteMax) return set_result(f, Status::InvalidArgs);
  char buf[abi::syscall::kDebugWriteMax];
  if (!copy_from_user(buf, f.rdi, len)) return set_result(f, Status::BadAddress);
  Process* p = current_process();
  kprint("[{}] {}", p->name, lib::core::StringView(buf, len));
  set_result(f, Status::Ok, len);
}

void sys_nanosleep(SyscallFrame& f) {
  uint64_t deadline = f.rdi;
  uint64_t now = platform::now_ns();
  if (deadline <= now) return set_result(f, Status::Ok);
  // Прерываемый сон (process.md §9): убийство процесса будит сразу.
  bool irq = (arch::x86_64::read_rflags() & arch::x86_64::kRflagsIf) != 0;
  arch::x86_64::cli();
  if (!sched::interrupted()) {
    sched::block_interruptible_until(deadline);
    sched::schedule();
    sched::end_interruptible();
  }
  if (irq) arch::x86_64::sti();
  set_result(f, sched::interrupted() && platform::now_ns() < deadline ? Status::Interrupted : Status::Ok);
}

}  // namespace

void init_syscall_this_cpu() {
  using namespace arch::x86_64;
  wrmsr(kMsrEfer, rdmsr(kMsrEfer) | kEferSce);
  // STAR[47:32] — CS ядра (SS = +8), STAR[63:48] — база для возврата в
  // 64-битный ring 3: CS = база + 16, SS = база + 8 (SDM §5.8.8). При базе
  // 0x10 это 0x20 (код пользователя) и 0x18 (данные), см. gdt.hpp.
  wrmsr(kMsrStar, (uint64_t{kKernelData} << 48) | (uint64_t{kKernelCode} << 32));
  wrmsr(kMsrLstar, reinterpret_cast<uint64_t>(&syscall_entry));
  wrmsr(kMsrFmask, kFmask);
}

}  // namespace kernel::proc

// power.md §2: при успехе не возвращается.
static abi::syscall::Status sys_system_power(uint32_t h, uint64_t action) {
  if (action != abi::syscall::kPowerOff && action != abi::syscall::kPowerReboot) return abi::syscall::Status::InvalidArgs;
  abi::syscall::Status s = kernel::ipc::get_power(h, abi::syscall::rights::kWrite);
  if (s != abi::syscall::Status::Ok) return s;
  (void)kernel::fs::sync_all();
  if (action == abi::syscall::kPowerOff) {
    kernel::acpi::power_off();
  } else {
    kernel::acpi::reboot();
  }
  return abi::syscall::Status::NotSupported;
}

extern "C" void syscall_dispatch(kernel::proc::SyscallFrame* frame) {
  using namespace kernel::proc;
  SyscallFrame& f = *frame;
  switch (static_cast<Number>(f.rax)) {
    case Number::AbiVersion:
      set_result(f, Status::Ok,
                 (uint64_t{abi::syscall::kVersionMajor} << 16) | abi::syscall::kVersionMinor);
      break;
    case Number::DebugWrite:
      sys_debug_write(f);
      break;
    case Number::ProcessExit:
      if (static_cast<int64_t>(f.rdi) == kExitKilled)
        kernel::kprint("proc: direct exit -1000, user rip={X}\n", f.rip);
      exit_current(static_cast<int64_t>(f.rdi));
    case Number::ThreadYield:
      kernel::sched::yield();
      set_result(f, Status::Ok);
      break;
    case Number::ClockMonotonic:
      set_result(f, Status::Ok, kernel::platform::now_ns());
      break;
    case Number::RuntimeQuery: {
      if (f.rdi > 8) {
        set_result(f, Status::InvalidArgs);
        break;
      }
      auto* thread = kernel::sched::current();
      auto* process = current_process();
      uint64_t value = 0;
      if (f.rdi == 0) value = process->pid;
      else if (f.rdi == 1) value = thread->id;
      else if (f.rdi == 5) value = kernel::mm::total_frame_count();
      else if (f.rdi == 6) value = kernel::mm::free_frame_count();
      else if (f.rdi == 7) value = kernel::smp::cpu_count();
      else if (f.rdi == 8) value = kernel::ipc::job_max_priority(process->job);
      else if (f.rdi == 4) {
        uint64_t hz = kernel::platform::tick_hz();
        if (!hz) { set_result(f, Status::NotSupported); break; }
        value = (1000000000ull + hz - 1) / hz;
      } else {
        kernel::sched::account_current_cpu_time();
        value = f.rdi == 2 ? __atomic_load_n(&process->cpu_ns, __ATOMIC_RELAXED)
                          : __atomic_load_n(&thread->cpu_ns, __ATOMIC_RELAXED);
      }
      set_result(f, Status::Ok, value);
      break;
    }
    case Number::ClockRealtime: {
      uint64_t ns = 0;
      auto status = kernel::platform::realtime_ns(&ns);
      set_result(f, status, ns);
      break;
    }
    case Number::RandomRead: {
      if (f.rsi > 256 || (f.rdx & ~uint64_t{1})) {
        set_result(f, Status::InvalidArgs);
        break;
      }
      uint8_t bytes[256] = {};
      auto status = kernel::platform::random_bytes(bytes, f.rsi, (f.rdx & 1) != 0);
      if (status == Status::Ok && f.rsi && !copy_to_user(f.rdi, bytes, f.rsi))
        status = Status::BadAddress;
      volatile uint8_t* wipe = bytes;
      for (size_t i = 0; i < sizeof bytes; ++i) wipe[i] = 0;
      set_result(f, status, status == Status::Ok ? f.rsi : 0);
      break;
    }
    case Number::Nanosleep:
      sys_nanosleep(f);
      break;
    case Number::HandleClose:
      set_result(f, kernel::ipc::sys_handle_close(static_cast<uint32_t>(f.rdi)));
      break;
    case Number::HandleDuplicate: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_handle_duplicate(static_cast<uint32_t>(f.rdi), f.rsi, &v), v);
      break;
    }
    case Number::HandleRevoke: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_handle_revoke(static_cast<uint32_t>(f.rdi), &v), v);
      break;
    }
    case Number::ChannelCreate:
      set_result(f, kernel::ipc::sys_channel_create(f.rdi));
      break;
    case Number::ChannelWrite:
      set_result(f, kernel::ipc::sys_channel_write(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx,
                                                   f.r10, f.r8));
      break;
    case Number::ChannelQuery:
      set_result(f,kernel::ipc::sys_channel_query(static_cast<uint32_t>(f.rdi),f.rsi));
      break;
    case Number::ChannelShutdown:
      set_result(f,kernel::ipc::sys_channel_shutdown(static_cast<uint32_t>(f.rdi),static_cast<uint32_t>(f.rsi)));
      break;
    case Number::ChannelRead: {
      uint64_t v = 0;
      Status s = kernel::ipc::sys_channel_read(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10,
                                               f.r8, f.r9, &v);
      set_result(f, s, v);
      break;
    }
    case Number::VmoCreate: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_vmo_create(f.rdi, &v), v);
      break;
    }
    case Number::VmoReserve: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_vmo_reserve(f.rdi, &v), v);
      break;
    }
    case Number::VmoMap: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_vmo_map(static_cast<uint32_t>(f.rdi), f.rsi, &v), v);
      break;
    }
    case Number::VmoUnmap:
      set_result(f, kernel::ipc::sys_vmo_unmap(f.rdi));
      break;
    case Number::VmoUnmapRange:
      set_result(f, kernel::ipc::sys_vmo_unmap_range(f.rdi, f.rsi));
      break;
    case Number::VmoProtect:
      set_result(f, kernel::ipc::sys_vmo_protect(f.rdi, f.rsi, f.rdx));
      break;
    case Number::PortCreate: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_port_create(&v), v);
      break;
    }
    case Number::PortWait:
      set_result(f, kernel::ipc::sys_port_wait(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx));
      break;
    case Number::DeviceInfo:
      set_result(f, kernel::ipc::sys_device_info(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::DeviceMapBar: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_device_map_bar(static_cast<uint32_t>(f.rdi), f.rsi, &v), v);
      break;
    }
    case Number::DeviceIrq: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_device_irq(static_cast<uint32_t>(f.rdi), f.rsi, &v), v);
      break;
    }
    case Number::InterruptAck:
      set_result(f, kernel::ipc::sys_interrupt_ack(static_cast<uint32_t>(f.rdi)));
      break;
    case Number::DmaAlloc: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_dma_alloc(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10,
                                               &v), v);
      break;
    }
    case Number::DeviceVendorCap: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_device_vendor_cap(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx,
                                                       f.r10, &v), v);
      break;
    }
    case Number::FsOpen: {
      uint64_t v = 0;
      set_result(f, kernel::fs::sys_fs_open(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::FileRead: {
      uint64_t v = 0;
      set_result(f, kernel::fs::sys_file_read(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::FileWrite: {
      uint64_t v = 0;
      set_result(f, kernel::fs::sys_file_write(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::FileSync:
      set_result(f, kernel::fs::sys_file_sync(static_cast<uint32_t>(f.rdi)));
      break;
    case Number::FsStat:
      set_result(f, kernel::fs::sys_fs_stat(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::DirRead: {
      uint64_t v = 0;
      set_result(f, kernel::fs::sys_dir_read(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::FsUnlink:
      set_result(f, kernel::fs::sys_fs_unlink(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx));
      break;
    case Number::FsUnlinkTyped:
      set_result(f,kernel::fs::sys_fs_unlink_typed(static_cast<uint32_t>(f.rdi),f.rsi,f.rdx,f.r10));
      break;
    case Number::FsRename:
      set_result(f,kernel::fs::sys_fs_rename(static_cast<uint32_t>(f.rdi),f.rsi,f.rdx,
                                          static_cast<uint32_t>(f.r10),f.r8,f.r9));
      break;
    case Number::FileResize:
      set_result(f, kernel::fs::sys_file_resize(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::FsVolumeStat:
      set_result(f, kernel::fs::sys_fs_volume_stat(f.rdi));
      break;
    case Number::FileLock:
      set_result(f, kernel::fs::sys_file_lock(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::SocketOpen: {
      uint64_t v = 0;
      set_result(f, kernel::net::sys_socket_open(static_cast<uint32_t>(f.rdi), f.rsi, &v), v);
      break;
    }
    case Number::SocketBind:
      set_result(f, kernel::net::sys_socket_bind(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::SocketListen:
      set_result(f, kernel::net::sys_socket_listen(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::SocketAccept: {
      uint64_t v = 0;
      set_result(f, kernel::net::sys_socket_accept(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, &v), v);
      break;
    }
    case Number::SocketConnect:
      set_result(f, kernel::net::sys_socket_connect(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx));
      break;
    case Number::SocketSend: {
      uint64_t v = 0;
      set_result(f, kernel::net::sys_socket_send(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::SocketSendDeadline: {
      uint64_t v = 0;
      set_result(f, kernel::net::sys_socket_send_deadline(static_cast<uint32_t>(f.rdi),
                                                          f.rsi, f.rdx, f.r10, f.r8, &v), v);
      break;
    }
    case Number::SocketRecv: {
      uint64_t v = 0;
      set_result(f, kernel::net::sys_socket_recv(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, f.r8, &v), v);
      break;
    }
    case Number::SocketShutdown:
      set_result(f, kernel::net::sys_socket_shutdown(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::NetInfo:
      set_result(f, kernel::net::sys_net_info(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::DnsResolve: {
      uint64_t v = 0;
      set_result(f, kernel::net::sys_dns_resolve(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::ProcessSpawn: {
      uint64_t v = 0;
      set_result(f, sys_process_spawn(f.rdi, &v), v);
      break;
    }
    case Number::ProcessKill:
      set_result(f, sys_process_kill(static_cast<uint32_t>(f.rdi)));
      break;
    case Number::ProcessInfo:
      set_result(f, sys_process_info(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::JobCreate: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_job_create(static_cast<uint32_t>(f.rdi), &v), v);
      break;
    }
    case Number::JobKill:
      set_result(f, sys_job_kill(static_cast<uint32_t>(f.rdi)));
      break;
    case Number::JobInfo:
      set_result(f, kernel::ipc::sys_job_info(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::ConsoleSetForeground:
      set_result(f, sys_console_set_foreground(static_cast<uint32_t>(f.rdi), static_cast<uint32_t>(f.rsi)));
      break;
    case Number::JobSetLimits:
      set_result(f, sys_job_set_limits(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::ThreadSetPriority:
      set_result(f, sys_thread_set_priority(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::SignalSend:
      set_result(f, sys_signal_send(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::SignalSetHandler:
      set_result(f, sys_signal_set_handler(f.rdi, f.rsi, f.rdx));
      break;
    case Number::SignalMask: {
      uint64_t v = 0;
      set_result(f, sys_signal_mask(f.rdi, f.rsi, &v), v);
      break;
    }
    case Number::SignalReturn:
      sys_signal_return();  // в обработчике — не возвращается
      set_result(f, Status::InvalidArgs);
      break;
    case Number::SignalAlarm:
      set_result(f, sys_signal_alarm(f.rdi));
      break;
    case Number::ThreadCreate: {
      uint64_t v = 0;
      set_result(f, sys_thread_create(f.rdi, f.rsi, f.rdx, &v), v);
      break;
    }
    case Number::ThreadExit:
      exit_current_thread(static_cast<int64_t>(f.rdi));
    case Number::ThreadInfo:
      set_result(f, kernel::ipc::sys_thread_info(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::FutexWait:
      set_result(f, sys_futex_wait(f.rdi, f.rsi, f.rdx));
      break;
    case Number::FutexWake: {
      uint64_t v = 0;
      set_result(f, sys_futex_wake(f.rdi, f.rsi, &v), v);
      break;
    }
    case Number::ThreadSetFs:
      set_result(f, sys_thread_set_fs(f.rdi));
      break;
    case Number::ConsoleRead: {
      uint64_t v = 0;
      set_result(f, kernel::console::sys_console_read(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, f.r10, &v), v);
      break;
    }
    case Number::ConsoleWrite: {
      uint64_t v = 0;
      set_result(f, kernel::console::sys_console_write(static_cast<uint32_t>(f.rdi), f.rsi, f.rdx, &v), v);
      break;
    }
    case Number::DisplayInfo:
      set_result(f, kernel::ipc::sys_display_info(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::DisplayMap: {
      uint64_t v = 0;
      set_result(f, kernel::ipc::sys_display_map(static_cast<uint32_t>(f.rdi), &v), v);
      break;
    }
    case Number::InputAttach:
      set_result(f, kernel::ipc::sys_input_attach(static_cast<uint32_t>(f.rdi), static_cast<uint32_t>(f.rsi)));
      break;
    case Number::DeviceInput:
      set_result(f, kernel::ipc::sys_device_input(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::AudioOpen: {
      uint64_t value = 0;
      Status status = kernel::ipc::sys_audio_open(static_cast<uint32_t>(f.rdi), &value);
      set_result(f, status, value);
      break;
    }
    case Number::SystemPower:
      set_result(f, sys_system_power(static_cast<uint32_t>(f.rdi), f.rsi));
      break;
    case Number::FsIdentity: {
      uint64_t node=0;
      bool directory=false;
      uint32_t rights=0;
      Status status=kernel::ipc::get_fs_node(static_cast<uint32_t>(f.rdi),0,&node,&directory,&rights);
      set_result(f,status,status==Status::Ok ? node : 0);
      break;
    }
    case Number::VmoSize: {
      uint64_t size=0;
      Status status=kernel::ipc::sys_vmo_size(static_cast<uint32_t>(f.rdi),&size);
      set_result(f,status,size);
      break;
    }
    case Number::HandleRights: {
      uint64_t rights=0;
      Status status=kernel::ipc::sys_handle_rights(static_cast<uint32_t>(f.rdi),&rights);
      set_result(f,status,rights);
      break;
    }
    case Number::ThreadPriority: {
      uint64_t priority=0;
      Status status=sys_thread_priority(f.rdi,&priority);
      set_result(f,status,priority);
      break;
    }
    case Number::ObjectUnbind:
      set_result(f, kernel::ipc::sys_object_unbind(static_cast<uint32_t>(f.rdi),static_cast<uint32_t>(f.rsi),f.rdx));
      break;
    case Number::ObjectWatch: {
      if (f.r10==0 || (f.r10&~uint64_t{3})!=0) set_result(f, Status::InvalidArgs);
      else {
        Status status=kernel::ipc::sys_object_bind(static_cast<uint32_t>(f.rdi),static_cast<uint32_t>(f.rsi),f.rdx,static_cast<uint32_t>(f.r10));
        if (status==Status::Ok) kernel::net::poll_socket_watches();
        set_result(f,status);
      }
      break;
    }
    case Number::ObjectBind:
      set_result(f, kernel::ipc::sys_object_bind(static_cast<uint32_t>(f.rdi),
                                                 static_cast<uint32_t>(f.rsi), f.rdx));
      break;
    default:
      set_result(f, Status::NotSupported);
      break;
  }
  // SYSRET с неканоническим RCX бросает #GP уже в ring 0, но со стеком
  // пользователя (SDM Vol. 2B, SYSRET). Адрес возврата из нижней половины
  // каноничен; иное возможно, только если SYSCALL стоял в самом конце нижней
  // половины, — такой процесс завершаем.
  kernel::sched::preempt_check();  // разбуженный поток важнее (process.md §8)
  check_kill();
  deliver_signals(f);
  if (f.rip >= abi::syscall::kUserTop) {
    kernel::kprint("proc: {} returned to non-canonical rip {X}, killed\n",
                   current_process()->name, f.rip);
    exit_current(kExitKilled);
  }
  f.rflags = (f.rflags & ~kFlagsUserForbidden) | kFlagIf;
}
