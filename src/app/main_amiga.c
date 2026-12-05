/* main_amiga.c - the BoingCast CLI on AmigaOS, one binary with two faces:
 * the Shell player and the commodity.
 *
 *   BoingCast RECEIVER,FILE,LIST/S,PORT/K/N,AUTH/K,AIRPLAY1/S,PASSWORD/K,PIN/K,VOLUME/N,MDNS/K
 *   (RECEIVER is an address or a name; LIST shows what mDNS finds)
 *
 * AUTH: TRANSIENT (default, falls back to the on-screen PIN), PIN, NONE, CAST (Google Cast),
 * PASSWORD. Runs on a 64 KB stack of its own. */
#include <exec/types.h>
#include <exec/tasks.h>
#include <dos/dos.h>
#include <dos/rdargs.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <string.h>
#include "bc_cli.h"
#include "../cx/bc_cx.h"

#include "../bc_version.h"
static const char version[] = BC_VSTRING("BoingCast");

#define TEMPLATE "RECEIVER,FILE,LIST/S,PORT/K/N,AUTH/K,AIRPLAY1/S,PASSWORD/K,PIN/K,VOLUME/N,MDNS/K"
enum { A_RECEIVER, A_FILE, A_LIST, A_PORT, A_AUTH, A_AP1, A_PASSWORD, A_PIN, A_VOLUME, A_MDNS, A_COUNT };

#define STACK_SIZE 65536

static int rc_out;

/* Case-insensitive keyword match for AUTH/K. */
static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return 0;
    }
    return *a == *b;
}

/* The Shell face: ReadArgs() the template into bc_cli_opts, open the host
 * and let bc_cli_run() do the rest. */
static void run(void)
{
    LONG args[A_COUNT];
    struct RDArgs *rd;
    bc_cli_opts o;
    bc_host *h;
    char err[128];

    memset(args, 0, sizeof args);
    rd = ReadArgs((STRPTR)TEMPLATE, args, NULL);
    if (!rd) {
        PrintFault(IoErr(), (STRPTR)"BoingCast");
        rc_out = RETURN_FAIL;
        return;
    }
    memset(&o, 0, sizeof o);
    o.receiver = (const char *)args[A_RECEIVER];
    o.file = (const char *)args[A_FILE];
    o.port = args[A_PORT] ? (unsigned)*(LONG *)args[A_PORT] : 0;
    o.list = args[A_LIST] ? BC_TRUE : BC_FALSE;
    o.mdns_server = (const char *)args[A_MDNS];
    o.auth = BC_AUTH_TRANSIENT;
    if (args[A_AUTH]) {
        const char *m = (const char *)args[A_AUTH];
        o.auth_given = BC_TRUE;
        if (ieq(m, "PIN")) o.auth = BC_AUTH_PIN;
        else if (ieq(m, "NONE")) o.auth = BC_AUTH_NONE;
        else if (ieq(m, "PASSWORD")) o.auth = BC_AUTH_PASSWORD;
        else if (ieq(m, "CAST")) o.auth = BC_AUTH_CAST;
    }
    o.airplay1 = args[A_AP1] ? BC_TRUE : BC_FALSE;
    if (o.airplay1) o.auth_given = BC_TRUE;
    o.password = (const char *)args[A_PASSWORD];
    o.pin = (const char *)args[A_PIN];
    o.volume = args[A_VOLUME] ? (int)*(LONG *)args[A_VOLUME] : -1;
    if (o.airplay1 && o.auth == BC_AUTH_TRANSIENT)
        o.auth = o.password ? BC_AUTH_PASSWORD : BC_AUTH_NONE;

    h = bc_host_open(err, sizeof err);
    if (!h) {
        PutStr((STRPTR)"BoingCast: ");
        PutStr((STRPTR)err);
        PutStr((STRPTR)"\n");
        rc_out = RETURN_FAIL;
    } else {
        rc_out = bc_cli_run(h, &o);
        bc_host_close(h);
    }
    FreeArgs(rd);
}

static int g_argc;
static char **g_argv;
static bc_bool g_cx;

/* Whichever face main() picked, running on the new stack. */
static void run_any(void)
{
    if (g_cx) rc_out = bc_cx_run(g_argc, g_argv);
    else run();
}

/* A commodity tooltype given in the Shell (CX_POPKEY=..., APPICON=YES ...)? */
static int is_tooltype(const char *a)
{
    static const char *const keys[] = { "CX_", "BUTTON=", "RECEIVER=", "LOCALUNIT=", "LOCALDELAY=", "LOCALWHEN=",
                                        "APPICON=", "TITLE=", "LOCALOFFSET=", "LANGUAGE=", "DONOTWAIT", NULL };
    int i, j;
    for (i = 0; keys[i]; i++) {
        for (j = 0; keys[i][j]; j++) {
            char c = a[j];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            if (c != keys[i][j]) break;
        }
        if (!keys[i][j]) return 1;
    }
    return 0;
}

/* From Workbench, from the Shell without arguments, or with tooltypes
 * as arguments (CX_POPKEY=..., APPICON=YES): the commodity. With a receiver,
 * a file or LIST: the CLI. Either way it runs on a fresh 64 KB stack (or on
 * the caller's stack when AllocVec() comes back empty). */
int main(int argc, char **argv)
{
    /* static: after the swap, automatic variables of this frame are on the
     * old stack and must not be addressed through the new stack pointer.
     * Swapping stacks under your own feet takes some discipline. */
    static struct StackSwapStruct sss;
    static APTR stack;
    stack = AllocVec(STACK_SIZE, MEMF_ANY);
    (void)version;
    g_argc = argc;
    g_argv = argv;
    g_cx = argc <= 1 || is_tooltype(argv[1]);
    if (!stack) {
        run_any();
        return rc_out;
    }
    sss.stk_Lower = stack;
    sss.stk_Upper = (ULONG)stack + STACK_SIZE;
    sss.stk_Pointer = (APTR)sss.stk_Upper;
    StackSwap(&sss);
    run_any();
    StackSwap(&sss);
    FreeVec(stack);
    return rc_out;
}
