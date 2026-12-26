#ifndef _UVM_VNODE_H_
#define _UVM_VNODE_H_
/* the shared pages of files mapped MAP_SHARED: see uvm_vnode.c */
struct vnode;
struct mount;
struct uio;

void	uvn_init(void);
void	uvn_attach(struct vnode *);
void	uvn_detach(struct vnode *);
int	uvn_lookup(struct vnode *, off_t, int n, int write, paddr_t *);
int	uvn_pagein(struct vnode *, off_t, int n, paddr_t);
int	uvn_changed(struct vnode *);	/* pages newer than the file? */
size_t	uvn_reclaim(size_t want);
void	uvn_sync(struct mount *);

/* for vfs_vops.c, under the mount lock */
int	uvn_fill(struct vnode *, off_t, int n, paddr_t);
int	uvn_read(struct vnode *, struct uio *, int ioflag);
void	uvn_wrote(struct vnode *, off_t, size_t);
void	uvn_truncated(struct vnode *, off_t);
int	uvn_flush(struct vnode *, off_t from, off_t to, char *buf);
#endif
