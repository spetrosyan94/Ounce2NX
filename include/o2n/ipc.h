#pragma once

/*
 * IPC trace: decodes the HIPC messages a game sends through
 * svcSendSyncRequest so the log shows which services and commands it uses,
 * and what they returned.
 *
 * Understood: HIPC headers and special headers, CMIF requests and responses
 * (plain and domain), CMIF control messages, TIPC. Service names come from
 * sm GetServiceHandle (CMIF command 1 or TIPC command 1) on the session
 * returned by svcConnectToNamedPort("sm:"). Sessions returned as move
 * handles by other services are named "<parent>:<cmd>". Domain objects are
 * shown as "<session>.<object id>".
 *
 * The trace reads messages, with three exceptions, all for Switch 2 requests
 * that Switch 1 services do not take as they are:
 *   o2n_ipc_translate renumbers a command that has a Switch 1 equivalent
 *   under another ID, in place, before the message is sent;
 *   o2n_ipc_local answers a Switch 2-only command itself, so it is never
 *   sent (see o2n/iface.h);
 *   the Switch 2 keyboard's configuration gets the Switch 1 layout in the
 *   game's buffer before its storage write is sent
 *   (o2n_ipc_kbd_config_fix).
 * To know which interface a domain object implements, the trace follows the
 * objects that known getters return.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "o2n/iface.h"

#define O2N_IPC_MAX_HANDLES 8
#define O2N_IPC_NAME_MAX 24

enum {
    O2N_IPC_REQUEST = 0,
    O2N_IPC_RESPONSE_CMIF = 1,
    O2N_IPC_RESPONSE_TIPC = 2,
};

typedef struct {
    uint32_t type;      /* HIPC message type */
    bool tipc;          /* request type >= 16, or a TIPC response */
    bool cmif;          /* CMIF header found */
    bool control;       /* CMIF control message (type 5 or 7) */
    bool domain;        /* CMIF domain header present */
    uint16_t domain_data_size;
    uint8_t domain_cmd; /* requests: 1 SendMessage, 2 Close */
    uint32_t object_id;
    uint32_t num_in_objects;  /* domain requests */
    uint32_t in_objects[4];   /* the first four of them */
    uint32_t num_out_objects; /* domain responses */
    uint32_t cmd;             /* requests: CMIF command id, or TIPC type - 16 */
    uint32_t result;          /* responses */
    bool send_pid;
    uint32_t num_copy, num_move;
    uint32_t handles[O2N_IPC_MAX_HANDLES]; /* copy handles first, then move */
    const uint8_t *payload;                /* arguments after the headers */
    size_t payload_size;                   /* bytes available (upper bound) */
    /* The first receive (B) buffer descriptor, if any. */
    uint32_t num_recv;
    uint64_t recv_addr, recv_size;
    uint8_t recv_mode;
} O2nIpcMsg;

/* Returns 0, or -1 if the message is malformed or larger than cap. A message
 * that is valid HIPC but not CMIF/TIPC returns 0 with cmif == tipc == false. */
int o2n_ipc_parse(const void *msg, size_t cap, int mode, O2nIpcMsg *out);

/* Calls fn for every memory range a request's descriptors name: X (pointer),
   A, B and W (buffers) and C (receive list), skipping empty ones. Returns
   how many, or -1 if the header does not fit cap (ranges before that point
   were reported). Safe on game threads. */
int o2n_ipc_buffers(const void *msg, size_t cap,
                    void (*fn)(void *ctx, uint64_t addr, uint64_t size), void *ctx);

/* --- trace state (thread safe) ------------------------------------------- */

/* Sends the request in msg (the message buffer of the game call being
   handled, cap bytes) on handle and returns the kernel result; the reply is
   then in msg. The SVC gate supplies the real send. */
typedef uint32_t (*O2nIpcSendFn)(void *ctx, uint32_t handle, void *msg, size_t cap);

typedef struct {
    uint32_t handle;
    char name[O2N_IPC_NAME_MAX];
    bool parsed;
    O2nIpcMsg req; /* payload pointer is not valid after the call */
    bool sm_get;   /* sm GetServiceHandle */
    char sm_name[9];
    int32_t sent_as; /* command ID after o2n_ipc_translate, -1 if unchanged */
    bool arg_changed; /* o2n_ipc_translate rewrote an argument value */
    O2nIface iface;  /* interface of the target object, if known */
    bool local;      /* answered by o2n_ipc_local, not sent */
    bool dump;       /* log the raw request and response words */
    bool aud_open;   /* sm GetServiceHandle("aud:u"), sent as "audout:u" */
    bool fs;         /* on the game's fsp-srv session, shared by its clones */
    /* The RomFS image a local IStorage object reads: 0 the game's own, 1 +
       slot a DLC's (o2n_ipc_set_dlc). */
    uint8_t image;
    uint32_t local_kernel_rc; /* the kernel result a local answer gives the game:
                                 0, or 0xf601 for the close of a shared session */
    /* For requests the runtime answers with sessions of its own (the aud:u
       bridge): set by the caller after o2n_ipc_begin. NULL: no such answer. */
    O2nIpcSendFn send;
    void *send_ctx;
    uint32_t (*make_idle_handle)(uint32_t *out);
    /* Set by o2n_ipc_end. */
    uint32_t result; /* kernel result, else the CMIF/TIPC result */
    uint32_t streak; /* consecutive failures of this command, 0 after a success */
    /* Library applet log: a storage access's offset and its first buffer. */
    uint64_t buf_off, buf_addr, buf_size;
    /* Scratch memory the request names in place of a game buffer (an album
       picture made smaller), freed by o2n_ipc_end. */
    void *scratch;
} O2nIpcCall;


void o2n_ipc_reset(void);
/* The asynchronous codec protocol uses the game's own software decoders. */
enum { O2N_OPUS_SYMBOLS = 8 };
extern const char *const o2n_opus_names[O2N_OPUS_SYMBOLS];
extern uintptr_t o2n_opus_sdk[O2N_OPUS_SYMBOLS];
void o2n_opus_transfer(uint32_t handle, uint64_t addr, uint64_t size);
int o2n_opus_ready(const uint32_t *handles, unsigned count);
bool o2n_opus_clear(uint32_t handle, bool reset, uint32_t *rc);

void o2n_ipc_name_handle(uint32_t handle, const char *name);
void o2n_ipc_forget(uint32_t handle);
/* Removes every recorded session (the game's sm:, services and sub-sessions)
   from the table and writes up to max of their handles to out. Returns the
   number written. The caller closes them. */
uint32_t o2n_ipc_take_all(uint32_t *out, uint32_t max);

/* Call after o2n_ipc_begin, before the message is sent. If the request is a
   Switch 2 command with a known Switch 1 equivalent (on the session's root
   object), rewrites its command ID in msg and sets c->sent_as. Logs the first
   use of each mapping. Returns the table index, or -1. */
int o2n_ipc_translate(O2nIpcCall *c, void *msg, size_t cap);
/* Call after o2n_ipc_translate. If the request must not reach the service
   (a Switch 2-only command, any command on a local object, or a request that
   passes a local object), writes the runtime's reply into msg, sets
   c->local and returns true; the caller then skips the real send, closes
   the request's move handles (written to close_out, up to
   O2N_IPC_MAX_HANDLES; *n_close is their count) and calls o2n_ipc_end with
   kernel result 0. */
bool o2n_ipc_local(O2nIpcCall *c, void *msg, size_t cap, uint32_t *close_out, uint32_t *n_close);
/* Before the gate maps a request's buffers for lazy memory: an IFile Read
   whose receive buffer is larger than O2N_IPC_CLIP_READ_MIN and than what
   the file holds from the read's offset is cut to that, its buffer and its
   size both. The service writes only the bytes it reads, so the game gets
   the same answer, and only those bytes need memory. The file's size comes
   from a GetSize request sent on handle with send (from msg, which is
   written back as it was before the cut). Any other request, or a GetSize
   that fails, leaves msg as it was. Returns whether the read was cut. */
#define O2N_IPC_CLIP_READ_MIN (16u << 20)
bool o2n_ipc_clip_file_read(uint32_t handle, void *msg, size_t cap, O2nIpcSendFn send,
                            void *send_ctx);
/* CloseHandle of a game session: true if the handle was one of several game
   references to one session (a fsp-srv clone the runtime answered with the
   same handle) and only the reference was dropped; then the handle must not
   be closed. */
bool o2n_ipc_release_alias(uint32_t handle);

/* The game's open sessions by service, as "name count, ..." in out (clones
   and sessions a command returned count under their service); *total gets
   the number of sessions. */
void o2n_ipc_session_census(char *out, size_t outsz, uint32_t *total);

/* Requests the game sends on its shared fsp-srv session (O2nIpcCall.fs).
   enter counts one and returns whether another was still in flight, so this
   one waits in the kernel's queue; leave gets that request's time in
   microseconds (0 if it did not wait). stats gives the counts and takes the
   longest wait since the last call. */
bool o2n_ipc_fs_enter(void);
void o2n_ipc_fs_leave(uint32_t waited_us);
void o2n_ipc_fs_stats(uint64_t *sent, uint64_t *waited, uint32_t *longest_us);

/* A RomFS image the runtime serves (romfs_io.c): the game's own for fsp-srv
   command 200. read(ctx, ...) copies size bytes at offset (both within
   size) to addr, a buffer of the game, and returns 0 or a result. Runs on
   game threads. */
typedef struct {
    uint64_t size;
    uint32_t (*read)(void *ctx, uint64_t offset, uint64_t addr, uint64_t size);
    void *ctx;
} O2nIpcRomStorage;

/* Before game entry. NULL (the default): command 200 goes to the service. */
void o2n_ipc_set_rom_storage(const O2nIpcRomStorage *rs);
/* A packed title (o2n/packed.h): its own RomFS holds the game's files, not
   the game's RomFS. With on, the fsp-srv commands that open the title's
   own data are never sent to the service: 200 OpenDataStorageByCurrentProcess
   while no image is served, 2 OpenDataFileSystemByCurrentProcess, 210 and
   212 (the batch-read forms of 200 and of the program index one). They are
   answered with O2N_FS_RC_PARTITION_NOT_FOUND, as for a title without a
   RomFS, each logged once. Off (the default): as before. Before game entry. */
void o2n_ipc_set_title_romfs(bool on);
/* The DLC served (o2n/dlc.h), each item's data an O2nIpcRomStorage. With
   at least one, the game's aoc:u session gets the local answers o2n_dlc_aoc
   names and fsp-srv 202 for a served data ID gets a local IStorage of that
   DLC's image; NULL or empty: aoc:u and 202 go to the system. Launcher
   thread, before game entry; s stays. */
struct O2nDlcSet;
void o2n_ipc_set_dlc(const struct O2nDlcSet *s);

/* ldr:ro, answered by the runtime (src/runtime/ro.c). The game's session is
   a real one (sm GetServiceHandle("ldr:ro")), so its lifetime is the
   kernel's; its CMIF commands never reach the system's ro, which cannot load
   a Switch 2 module. RegisterProcessHandle (4) is answered at once, after
   one control round trip on the real session so that it takes about as long
   as on hardware (a game's thread reads its arguments from its starter's
   stack meanwhile; nxnative docs/reference/threads.md). The
   others run on a runtime thread through run. */
typedef struct {
    uint32_t cmd;    /* 0 map, 1 unmap, 2/10 register NRR, 3 unregister NRR */
    uint64_t arg[4]; /* the arguments after the process ID placeholder */
    uint64_t out;    /* command 0: the module's address */
} O2nIpcRoReq;
typedef uint32_t (*O2nIpcFn)(void *ctx);
/* Runs fn(ctx) on a thread with libnx state and returns its result, or its
   own failure (o2n_gfx_run). Safe on game threads. */
typedef uint32_t (*O2nIpcRunFn)(O2nIpcFn fn, void *ctx, uint32_t timeout_ms);
/* Before game entry. serve NULL (the default): every command but 4 fails
   with O2N_IPC_RC_UNKNOWN_COMMAND, logged. */
void o2n_ipc_set_ro(O2nIpcFn serve, O2nIpcRunFn run, uint32_t timeout_ms);

/* Boot, before the game runs: the language code (at most 7 bytes) the game
   gets from IApplicationFunctions 21 (GetDesiredLanguage) in place of the
   console's answer (the language setting, else game.ini's). NULL or "": the
   console's answer.
   The console's answer is logged once either way. */
void o2n_ipc_set_language(const char *code);

/* The check that game memory may be read (the gate's o2n_gate_readable),
   for the argument bytes in the library applet log. NULL, the default and
   the host's: the log gives sizes only. */
void o2n_ipc_set_readable(bool (*fn)(uint64_t addr, uint64_t size));
/* Whether the game's memory at [addr, addr + size) can be written, for the
   keyboard configuration fix below. NULL, the default and the host's: no
   fix. */
void o2n_ipc_set_writable(bool (*fn)(uint64_t addr, uint64_t size));
/* Memory for requests that need a buffer of the runtime's own (an album
   picture made 1280x720): alloc and release run on game threads. NULL, the
   default: such requests go out unchanged, with an error logged once. */
void o2n_ipc_set_scratch(void *(*alloc)(size_t align, size_t size), void (*release)(void *p));
/* Maps the game's memory at [addr, addr + size) now (the gate's
   o2n_gate_commit: lazy memory and what reclaims gave back), for memory a
   service maps for a device although the request only names it, such as an
   audio memory pool to attach. Returns 0 or the map's result. NULL, the
   default and the host's: nothing is mapped. */
void o2n_ipc_set_commit(uint32_t (*fn)(uint64_t addr, uint64_t size));
/* A 1920x1080 RGBA8 picture (rows of 1920 x 4 bytes) as 1280x720 (rows of
   1280 x 4 bytes): each output pixel is the rounded area average of the
   input pixels it covers. Calls nothing. */
void o2n_ipc_album_scale(const uint8_t *src, uint8_t *dst);

/* The Switch 2 SDK's keyboard configuration (0x530 bytes): the fields the
   Switch 2 layout moved go to their Switch 1 places, in place (ipc.c has the
   table). False, unchanged, for any other size. *f gets the values read. */
#define O2N_KBD_GEN2_SIZE 0x530u
typedef struct {
    uint8_t utf8, newline, blur, text_check;
    uint32_t text_off, text_len, dict_entries;
} O2nKbdFix;
bool o2n_ipc_kbd_config_fix(uint8_t *cfg, uint64_t size, O2nKbdFix *f);

/* Milliseconds since boot, for the uptime on am message lines. NULL, the
   default and the host's: no uptime. */
void o2n_ipc_set_clock(uint64_t (*ms)(void));

/* Called with the game's new focus state (1 in focus, 2 out of focus, 3 in
   the background) each time it asks and the answer changed. NULL, the
   default: nothing is called. */
void o2n_ipc_set_focus_hook(void (*fn)(int focus));

/* Called with true each time the game asks for its CPU boost
   (ICommonStateGetter SetCpuBoostMode FastLoad: on a Switch 1 the system
   then runs the CPU at 1785 MHz and the GPU at 77 MHz), false when it asks
   for it off. NULL, the default: nothing is called. */
void o2n_ipc_set_boost_hook(void (*fn)(bool on));

/* fs results (module 2) the RomFS storage answers with. */
#define O2N_FS_RC(desc) (2u | ((uint32_t)(desc) << 9))
#define O2N_FS_RC_OUT_OF_RANGE O2N_FS_RC(3005)
#define O2N_FS_RC_INVALID_OFFSET O2N_FS_RC(6061)
#define O2N_FS_RC_NULLPTR_ARGUMENT O2N_FS_RC(6063)
/* What fs answers fsp-srv 200 of a title without a RomFS (iface.c). */
#define O2N_FS_RC_PARTITION_NOT_FOUND O2N_FS_RC(1001)

/* Finds a real (not local) domain object of the given interface that the
   game holds, e.g. its ISelfController. Returns false if there is none. */
bool o2n_ipc_find_object(O2nIface iface, uint32_t *handle, uint32_t *object_id);

/* First ID of the runtime's local domain objects. Far above the IDs am hands
   out (two digits on hardware), so the two cannot collide. */
#define O2N_IPC_LOCAL_ID_BASE 0x4F320000u

/* Writes the handle's name (or "h<hex>") to out. */
void o2n_ipc_handle_name(uint32_t handle, char *out, size_t outsz);

/* The longest request a game thread sent to a service (a SendSyncRequest
   not answered in the runtime) since the last call, in CPU ticks, with its
   session handle and command id; the time goes back to 0. Any thread. */
void o2n_ipc_frame_longest(uint64_t *ticks, uint32_t *handle, uint32_t *cmd);

/* Call around the real svcSendSyncRequest. msg is the thread's message
 * buffer (TLS or the user buffer); trace_mode is an O2nTraceMode. */
void o2n_ipc_begin(O2nIpcCall *c, uint32_t handle, const void *msg, size_t cap);
/* msg holds the reply; o2n_ipc_end may change it (see o2n_ipc_set_language). */
void o2n_ipc_end(O2nIpcCall *c, uint32_t kernel_rc, void *msg, size_t cap, int trace_mode);

/* The kernel's answer to a close request once the server closed the session
   (libnx KernelError_ConnectionClosed, 123): counted as a success. */
#define O2N_IPC_KERNEL_SESSION_CLOSED 0xf601u
/* Count of distinct (session, object, command) keys, of all calls and of
   failures. */
void o2n_ipc_stats(uint32_t *keys, uint64_t *calls, uint64_t *failures);
/* Logs how many calls were made since its last call and the three
   (session, object, command) keys that made most of them: what a game that
   seems stuck keeps asking for. */
void o2n_ipc_log_busiest(void);
/* The console mode in am's last GetOperationMode answer to the game, as
   the game got it (o2n_ipc_set_console_mode): 0 handheld, 1 docked, -1
   before the game asked. The game asks again when am tells it the mode
   changed. */
int o2n_ipc_operation_mode(void);
/* The console mode the game is told (O2nConsoleMode, the settings'
   console_mode): auto passes am's answers; handheld or docked rewrites
   ICommonStateGetter's GetOperationMode (0 or 1), GetPerformanceMode (0 or
   1) and GetDefaultDisplayResolution (1280x720 or 1920x1080) answers to
   that mode, whatever mode the console is in. */
void o2n_ipc_set_console_mode(int mode);
