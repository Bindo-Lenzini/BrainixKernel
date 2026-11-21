// BrainixKernel — PID / mount / net namespaces.
#ifndef BRAINIX_NS_H
#define BRAINIX_NS_H

#include <stdint.h>

#define CLONE_NEWPID  0x00000001u
#define CLONE_NEWNS   0x00000002u
#define CLONE_NEWNET  0x00000004u

struct task;

typedef struct pid_ns {
    int ref;
    struct pid_ns *parent;
    uint64_t next_local;
} pid_ns_t;

typedef struct mnt_ns {
    int ref;
    int allow_bkfs;
    int allow_initrd;
} mnt_ns_t;

typedef struct net_ns {
    int ref;
    uint64_t id;
    int isolated;
} net_ns_t;

typedef struct nsproxy {
    int ref;
    pid_ns_t *pid;
    mnt_ns_t *mnt;
    net_ns_t *net;
} nsproxy_t;

void        ns_init(void);
nsproxy_t  *ns_root(void);
nsproxy_t  *ns_copy(const nsproxy_t *src);
void        ns_get(nsproxy_t *ns);
void        ns_put(nsproxy_t *ns);
int         ns_unshare(struct task *t, uint32_t flags);
uint64_t    ns_alloc_pid(struct task *t);
int         ns_same_pid(const struct task *a, const struct task *b);
uint64_t    ns_net_id(const struct task *t);
int         ns_net_isolated(const struct task *t);
int         ns_allow_bkfs(const struct task *t);
int         ns_allow_initrd(const struct task *t);

#endif
