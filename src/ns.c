#include "ns.h"
#include "task.h"
#include "heap.h"
#include "random.h"

static nsproxy_t *g_root;

static pid_ns_t *pid_ns_alloc(pid_ns_t *parent) {
    pid_ns_t *p = (pid_ns_t *)kmalloc(sizeof(*p));
    if (!p) return 0;
    p->ref = 1;
    p->parent = parent;
    p->next_local = 1;
    if (parent) parent->ref++;
    return p;
}

static mnt_ns_t *mnt_ns_alloc(const mnt_ns_t *src) {
    mnt_ns_t *m = (mnt_ns_t *)kmalloc(sizeof(*m));
    if (!m) return 0;
    m->ref = 1;
    if (src) {
        m->allow_bkfs = src->allow_bkfs;
        m->allow_initrd = src->allow_initrd;
    } else {
        m->allow_bkfs = 1;
        m->allow_initrd = 1;
    }
    return m;
}

static net_ns_t *net_ns_alloc(const net_ns_t *src, int isolated) {
    net_ns_t *n = (net_ns_t *)kmalloc(sizeof(*n));
    if (!n) return 0;
    n->ref = 1;
    n->id = src && !isolated ? src->id : random_u64();
    n->isolated = isolated;
    return n;
}

static void pid_ns_put(pid_ns_t *p) {
    while (p) {
        pid_ns_t *parent = p->parent;
        if (--p->ref > 0) return;
        kfree(p);
        p = parent;
    }
}

static void mnt_ns_put(mnt_ns_t *m) {
    if (!m) return;
    if (--m->ref == 0) kfree(m);
}

static void net_ns_put(net_ns_t *n) {
    if (!n) return;
    if (--n->ref == 0) kfree(n);
}

void ns_init(void) {
    g_root = (nsproxy_t *)kmalloc(sizeof(*g_root));
    if (!g_root) return;
    g_root->ref = 1;
    g_root->pid = pid_ns_alloc(0);
    g_root->mnt = mnt_ns_alloc(0);
    g_root->net = net_ns_alloc(0, 0);
}

nsproxy_t *ns_root(void) {
    return g_root;
}

void ns_get(nsproxy_t *ns) {
    if (ns) ns->ref++;
}

void ns_put(nsproxy_t *ns) {
    if (!ns) return;
    if (--ns->ref > 0) return;
    pid_ns_put(ns->pid);
    mnt_ns_put(ns->mnt);
    net_ns_put(ns->net);
    kfree(ns);
}

nsproxy_t *ns_copy(const nsproxy_t *src) {
    if (!src) src = g_root;
    if (!src) return 0;
    nsproxy_t *n = (nsproxy_t *)kmalloc(sizeof(*n));
    if (!n) return 0;
    n->ref = 1;
    n->pid = src->pid;
    n->mnt = src->mnt;
    n->net = src->net;
    if (n->pid) n->pid->ref++;
    if (n->mnt) n->mnt->ref++;
    if (n->net) n->net->ref++;
    return n;
}

static uint64_t alloc_ns_pid(pid_ns_t *pid) {
    if (!pid) return 0;
    return pid->next_local++;
}

int ns_unshare(struct task *t, uint32_t flags) {
    if (!t || !t->ns) return -1;
    nsproxy_t *n = ns_copy(t->ns);
    if (!n) return -1;

    if (flags & CLONE_NEWPID) {
        pid_ns_t *p = pid_ns_alloc(t->ns->pid);
        if (!p) { ns_put(n); return -1; }
        pid_ns_put(n->pid);
        n->pid = p;
        t->ns_pid = alloc_ns_pid(p);
    }
    if (flags & CLONE_NEWNS) {
        mnt_ns_t *m = mnt_ns_alloc(t->ns->mnt);
        if (!m) { ns_put(n); return -1; }
        m->allow_bkfs = 0;
        mnt_ns_put(n->mnt);
        n->mnt = m;
    }
    if (flags & CLONE_NEWNET) {
        net_ns_t *net = net_ns_alloc(t->ns->net, 1);
        if (!net) { ns_put(n); return -1; }
        net_ns_put(n->net);
        n->net = net;
    }

    ns_put(t->ns);
    t->ns = n;
    return 0;
}

int ns_same_pid(const struct task *a, const struct task *b) {
    if (!a || !b || !a->ns || !b->ns) return 1;
    return a->ns->pid == b->ns->pid;
}

uint64_t ns_net_id(const struct task *t) {
    if (!t || !t->ns || !t->ns->net) return 0;
    return t->ns->net->id;
}

int ns_net_isolated(const struct task *t) {
    if (!t || !t->ns || !t->ns->net) return 0;
    return t->ns->net->isolated;
}

int ns_allow_bkfs(const struct task *t) {
    if (!t || !t->ns || !t->ns->mnt) return 1;
    return t->ns->mnt->allow_bkfs;
}

int ns_allow_initrd(const struct task *t) {
    if (!t || !t->ns || !t->ns->mnt) return 1;
    return t->ns->mnt->allow_initrd;
}

uint64_t ns_alloc_pid(struct task *t) {
    if (!t || !t->ns || !t->ns->pid) return t ? t->id : 0;
    t->ns_pid = alloc_ns_pid(t->ns->pid);
    return t->ns_pid;
}
