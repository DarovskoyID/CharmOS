#pragma once
// Syscall ABI v1.18. Нормативные документы — docs/abi/syscalls.md (v1.0),
// docs/abi/ipc.md (v1.1), docs/abi/driver.md (v1.2), docs/abi/block.md и
// docs/abi/fs.md (v1.3), docs/abi/net.md и docs/abi/socket.md (v1.4),
// docs/abi/process.md и docs/abi/console.md (v1.5), docs/abi/pkg.md (v1.6).
// Номера вызовов и коды статусов никогда не переиспользуются и не меняют смысл.

#include <stdint.h>

namespace abi::syscall {

inline constexpr uint16_t kVersionMajor = 1;
inline constexpr uint16_t kVersionMinor = 26;

// §5
enum class Number : uint64_t {
  AbiVersion = 0,
  DebugWrite = 1,
  ProcessExit = 2,
  ThreadYield = 3,
  ClockMonotonic = 4,
  Nanosleep = 5,
  // v1.1 (docs/abi/ipc.md §6, §8)
  HandleClose = 6,
  HandleDuplicate = 7,
  ChannelCreate = 8,
  ChannelWrite = 9,
  ChannelRead = 10,
  VmoCreate = 11,
  VmoMap = 12,
  VmoUnmap = 13,
  HandleRevoke = 14,
  // v1.2 (docs/abi/driver.md §6)
  PortCreate = 15,
  PortWait = 16,
  ObjectBind = 17,
  DeviceInfo = 18,
  DeviceMapBar = 19,
  DeviceIrq = 20,
  InterruptAck = 21,
  DmaAlloc = 22,
  // v1.3 (docs/abi/fs.md §4, docs/abi/driver.md §9)
  FsOpen = 23,
  FileRead = 24,
  FileWrite = 25,
  FileSync = 26,
  FsStat = 27,
  DirRead = 28,
  FsUnlink = 29,
  FileResize = 30,
  DeviceVendorCap = 31,
  // v1.4 (docs/abi/socket.md §3)
  SocketOpen = 32,
  SocketBind = 33,
  SocketListen = 34,
  SocketAccept = 35,
  SocketConnect = 36,
  SocketSend = 37,
  SocketRecv = 38,
  SocketShutdown = 39,
  NetInfo = 40,
  DnsResolve = 41,
  // v1.5 (docs/abi/process.md, docs/abi/console.md)
  ProcessSpawn = 42,
  ProcessKill = 43,
  ProcessInfo = 44,
  ConsoleRead = 45,
  ConsoleWrite = 46,
  ThreadCreate = 47,
  ThreadExit = 48,
  ThreadInfo = 49,
  FutexWait = 50,
  FutexWake = 51,
  ThreadSetFs = 52,
  JobCreate = 53,
  JobKill = 54,
  JobInfo = 55,
  ConsoleSetForeground = 56,
  JobSetLimits = 57,
  ThreadSetPriority = 58,
  SignalSend = 59,
  SignalSetHandler = 60,
  SignalMask = 61,
  SignalReturn = 62,
  SignalAlarm = 63,
  SystemPower = 64,  // v1.7, power.md §2
  DisplayInfo = 65,  // v1.8, display.md §2
  DisplayMap = 66,
  InputAttach = 67,  // v1.8, input.md §2
  DeviceInput = 68,  // v1.10, input-driver.md
  AudioOpen = 69,  // v1.11, audio.md
  ClockRealtime = 70,  // v1.12, time-random.md
  RandomRead = 71,
  RuntimeQuery = 72,  // v1.13, runtime-query.md
  ObjectUnbind = 73,  // v1.14, object-watch.md
  ObjectWatch = 74,
  FsIdentity = 75,  // v1.15, fs-identity.md
  VmoSize = 76,  // v1.16, application-sdk.md
  ThreadPriority = 77,
  HandleRights = 78,
  FsUnlinkTyped = 79,  // v1.17, libc-directory.md
  FsRename = 80,
  ChannelQuery = 81,
  ChannelShutdown = 82,
  VmoProtect = 83,  // v1.19, executable/W^X memory
  VmoReserve = 84,  // v1.21, lazy VMO backing
  VmoUnmapRange = 85,  // v1.22, partial unmap of an existing mapping
  SocketSendDeadline = 86,  // v1.23, TCP/UDP send with an explicit deadline
  FsVolumeStat = 87,  // v1.25, fs.md §4.3
  FileLock = 88,  // v1.26, fs.md section 7.1
};

// display.md §2.1.
struct DisplayInfo {
  uint32_t width;
  uint32_t height;
  uint32_t pitch;
  uint32_t format;
  uint64_t size;
  uint64_t reserved;
};
static_assert(sizeof(DisplayInfo) == 32);
static_assert(__builtin_offsetof(DisplayInfo, size) == 16);
// input.md §3.
struct InputRingHeader {
  char magic[4];  // "INPR"
  uint32_t version;
  uint32_t capacity;
  uint32_t reserved;
  uint32_t head;
  uint32_t tail;
  uint32_t dropped;
  uint8_t pad[36];
};
static_assert(sizeof(InputRingHeader) == 64);
static_assert(__builtin_offsetof(InputRingHeader, head) == 16 && __builtin_offsetof(InputRingHeader, dropped) == 24);
struct InputEvent {
  uint64_t time_ns;
  uint16_t type;
  uint16_t code;
  int32_t value;
  int32_t x;
  int32_t y;
};
static_assert(sizeof(InputEvent) == 24);
inline constexpr uint16_t kInputKey = 1, kInputMotion = 2, kInputButton = 3, kInputWheel = 4;
inline constexpr uint64_t kInputRingMax = 64 * 1024;

inline constexpr uint32_t kDisplayBgrx = 1;
inline constexpr uint32_t kDisplayRgbx = 2;

// system_power: действие (power.md §2).
inline constexpr uint64_t kPowerOff = 1;
inline constexpr uint64_t kPowerReboot = 2;

// Пакет порта (docs/abi/driver.md §4).
struct PortPacket {
  uint64_t key;
  uint32_t type;
  uint32_t reserved;
  uint64_t data0;
  uint64_t data1;
};
static_assert(sizeof(PortPacket) == 32);
inline constexpr uint32_t kPacketInterrupt = 1;
inline constexpr uint32_t kPacketChannelReadable = 2;
inline constexpr uint32_t kPacketPeerClosed = 3;
inline constexpr uint32_t kPacketSocketReadable = 4;  // socket.md §3
inline constexpr uint32_t kPacketSocketWritable = 5;
inline constexpr uint32_t kPacketProcessExited = 6;   // process.md §3.3
inline constexpr uint32_t kPacketConsoleReadable = 7; // console.md §1
inline constexpr uint32_t kPacketThreadExited = 8;    // process.md §4
inline constexpr uint32_t kPacketJobEmpty = 9;        // process.md §5
inline constexpr uint32_t kPacketInputReadable = 10;  // input.md §2
inline constexpr uint32_t kPacketChannelWritable = 11; // channel-control.md
struct ChannelState {
  uint64_t queued_bytes;
  uint32_t messages;
  uint32_t flags;
};
static_assert(sizeof(ChannelState)==16);
static_assert(__builtin_offsetof(ChannelState,messages)==8);
static_assert(__builtin_offsetof(ChannelState,flags)==12);
inline constexpr uint32_t kPortMaxPackets = 64;

// Описание устройства для драйвера (docs/abi/driver.md §6.1).
struct DeviceInfo {
  uint16_t segment;
  uint8_t bus;
  uint8_t device;
  uint8_t function;
  uint8_t revision;
  uint16_t vendor;
  uint16_t device_id;
  uint16_t reserved0;
  uint32_t class_code;   // класс << 16 | подкласс << 8 | prog-if
  uint32_t irq_count;    // сколько индексов принимает device_irq
  uint32_t flags;        // kDeviceDma: dma_alloc доступен
  uint64_t bar_size[6];  // 0 — BAR отсутствует или это порты ввода-вывода
  uint8_t bar_kind[6];   // kBarAbsent / kBarMem32 / kBarMem64 / kBarIo
  uint8_t reserved1[2];
};
static_assert(sizeof(DeviceInfo) == 80);
static_assert(__builtin_offsetof(DeviceInfo, class_code) == 12);
static_assert(__builtin_offsetof(DeviceInfo, bar_size) == 24);
static_assert(__builtin_offsetof(DeviceInfo, bar_kind) == 72);
inline constexpr uint8_t kBarAbsent = 0;
inline constexpr uint8_t kBarMem32 = 1;
inline constexpr uint8_t kBarMem64 = 2;
inline constexpr uint8_t kBarIo = 3;
inline constexpr uint32_t kDeviceDma = 1u << 0;
inline constexpr uint64_t kDmaContiguous = 1u << 0;  // флаг dma_alloc

// Состояние потока (docs/abi/process.md §4).
struct ThreadInfo {
  uint32_t state;
  uint32_t reserved;
  int64_t exit_code;
};
static_assert(sizeof(ThreadInfo) == 16);
static_assert(__builtin_offsetof(ThreadInfo, exit_code) == 8);
inline constexpr uint32_t kThreadRunning = 1;
inline constexpr uint32_t kThreadExited = 2;

// Права хендла (docs/abi/ipc.md §3).
namespace rights {
inline constexpr uint32_t kDuplicate = 1u << 0;
inline constexpr uint32_t kTransfer = 1u << 1;
inline constexpr uint32_t kRead = 1u << 2;
inline constexpr uint32_t kWrite = 1u << 3;
inline constexpr uint32_t kMap = 1u << 4;
inline constexpr uint32_t kExec = 1u << 5;  // v1.19: map VMO executable (W^X)
inline constexpr uint32_t kAll = kDuplicate | kTransfer | kRead | kWrite | kMap;
inline constexpr uint32_t kChannelDefault = kDuplicate | kTransfer | kRead | kWrite;
inline constexpr uint32_t kPortDefault = kDuplicate | kTransfer | kRead | kWrite;
inline constexpr uint32_t kDeviceDefault = kRead | kWrite | kMap;  // без Duplicate/Transfer
inline constexpr uint32_t kInterruptDefault = kRead | kWrite;
inline constexpr uint32_t kMmioDefault = kRead | kWrite | kMap;
inline constexpr uint32_t kVmoDefault = kAll | kExec;
// v1.4 (docs/abi/socket.md §1): права хендла Net.
inline constexpr uint32_t kNetConnect = 1u << 8;
inline constexpr uint32_t kNetListen = 1u << 9;
inline constexpr uint32_t kNetListenLow = 1u << 10;
inline constexpr uint32_t kNetResolve = 1u << 11;
inline constexpr uint32_t kNetAll = kNetConnect | kNetListen | kNetListenLow | kNetResolve;
inline constexpr uint32_t kSocketDefault = kDuplicate | kTransfer | kRead | kWrite;
// v1.5 (docs/abi/process.md §3.1, §5).
inline constexpr uint32_t kSignal = 1u << 12;
inline constexpr uint32_t kSpawn = 1u << 13;
}  // namespace rights

inline constexpr uint32_t kInvalidHandle = 0;
inline constexpr uint32_t kMaxHandles = 1024;          // на процесс (ipc.md §2)
inline constexpr uint64_t kChannelMaxBytes = 64 * 1024;  // ipc.md §4
inline constexpr uint32_t kChannelMaxHandles = 16;
inline constexpr uint32_t kChannelMaxQueue = 64;
inline constexpr uint64_t kVmoMaxSize = 1ull << 30;     // ipc.md §5

// §3
enum class Status : uint64_t {
  Ok = 0,
  NotSupported = 1,
  InvalidArgs = 2,
  BadAddress = 3,
  NoMemory = 4,
  BadHandle = 5,
  AccessDenied = 6,
  WrongType = 7,
  WouldBlock = 8,
  TimedOut = 9,
  PeerClosed = 10,
  OutOfRange = 11,
  BufferTooSmall = 12,
  Busy = 13,
  // v1.3 (docs/abi/fs.md §6)
  IoError = 14,
  NotFound = 15,
  AlreadyExists = 16,
  NoSpace = 17,
  // v1.4 (docs/abi/socket.md §4)
  ConnectionRefused = 18,
  ConnectionReset = 19,
  NetUnreachable = 20,
  AddressInUse = 21,
  // v1.5 (docs/abi/process.md §10)
  Interrupted = 22,
  CrossDevice = 23,  // v1.17, directory-relative rename
};

// §4
inline constexpr uint64_t kUserTop = 0x0000800000000000ull;
inline constexpr uint64_t kInfiniteDeadline = ~uint64_t{0};
inline constexpr uint64_t kDebugWriteMax = 4096;

}  // namespace abi::syscall
