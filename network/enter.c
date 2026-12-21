/* The only file-capability executable. Accept a netns FD solely from Terminal9's
 * installed root broker, enter it, drop capabilities, then exec as the same UID. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int fail(const char *what) {
    fprintf(stderr, "terminal9-network-enter: %s\n", what);
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 3)
        return fail("usage: terminal9-network-enter <pane> <program> [args...]");
    if (strlen(argv[1]) != 13 || strncmp(argv[1], "pane-", 5) || argv[2][0] != '/' ||
        getuid() != geteuid())
        return fail("invalid pane, shell path, or setuid execution");
    for (char *p = argv[1]+5; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_')) return fail("invalid pane identifier");
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "/run/terminal9-network/%s/join", argv[1]);
    int s = socket(AF_UNIX, SOCK_SEQPACKET|SOCK_CLOEXEC, 0);
    if (s < 0) { perror("terminal9-network-enter: socket"); return 1; }
    // The broker services join only once; a second enter must fail, not hang.
    struct timeval tv = {10, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    // The pane directory appears just before the broker's reply, but under
    // load it can lag a few milliseconds; retry briefly on ENOENT rather
    // than killing the pane on a startup race.
    for (int attempt = 0; connect(s, (void *)&a, sizeof a); attempt++) {
        if ((errno != ENOENT && errno != ECONNREFUSED) || attempt >= 30) {
            perror("terminal9-network-enter: connect");
            close(s);
            return 1;
        }
        struct timespec pause = {0, 100000000};
        nanosleep(&pause, NULL);
    }
    struct ucred peer;
    socklen_t n = sizeof peer;
    if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &peer, &n) || peer.uid != 0) {
        fail("network broker is unavailable or not owned by root");
        close(s);
        return 1;
    }
    char byte;
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int))]; } buf;
    struct msghdr msg = {.msg_iov=&iov, .msg_iovlen=1, .msg_control=buf.buf,
                         .msg_controllen=sizeof buf.buf};
    if (recvmsg(s, &msg, MSG_CMSG_CLOEXEC) != 1) {
        fail("broker closed or timed out before returning a network namespace");
        close(s);
        return 1;
    }
    if (byte != 'N' || (msg.msg_flags & MSG_CTRUNC))
        return fail("broker returned an invalid namespace reply");
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(int)))
        return fail("broker did not return a network namespace FD");
    int ns;
    memcpy(&ns, CMSG_DATA(c), sizeof ns);
    if (setns(ns, CLONE_NEWNET)) { perror("Terminal9: network isolation failed"); return 1; }
    close(ns); close(s);
    // capset clears the process sets but not the bounding set; drop the
    // capabilities this helper was granted so no later exec can raise them
    // again. Dropping from the bounding set needs CAP_SETPCAP, so the file
    // capability must grant cap_setpcap as well as cap_sys_admin.
    if (prctl(PR_CAPBSET_DROP, CAP_SYS_ADMIN) ||
        prctl(PR_CAPBSET_DROP, CAP_SETPCAP)) {
        perror("Terminal9: drop capability bounding set");
        return 1;
    }
    struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct caps[2] = {{0}};
    if (syscall(SYS_capset, &h, caps)) { perror("Terminal9: drop capabilities"); return 1; }
    /* A shell must never inherit a host-network socket or the pane lease. */
    if (close_range(3, ~0U, 0)) { perror("Terminal9: close inherited descriptors"); return 1; }
    execv(argv[2], argv+2);
    perror("Terminal9: exec shell");
    return 1;
}
