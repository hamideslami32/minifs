/*
 * minifs - a small in-memory filesystem on top of libfuse (FUSE 3 API).
 *
 * All files and directories live in RAM as a tree of struct node.
 * Optionally the tree is loaded from / saved to an image file, so the
 * contents survive an unmount (-o image=FILE).  A byte quota can be set
 * with -o maxsize=MB; writes beyond it fail with ENOSPC.
 *
 * Build:  make
 * Run:    ./minifs [-f] [-o maxsize=MB,image=FILE] MOUNTPOINT
 */

#define FUSE_USE_VERSION 31
#define _GNU_SOURCE

#include <fuse.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1 << 1)
#endif

#define NAME_LIMIT   255          /* longest allowed file name */
#define BLOCK_SIZE   4096
#define MAX_INODES   (1u << 20)   /* only used for statfs reporting */
#define MAX_DEPTH    1024         /* guard against corrupt images */
#define IMAGE_MAGIC  "MINIFS-IMG1\n"

/* ------------------------------------------------------------------ */
/* Data structures                                                    */
/* ------------------------------------------------------------------ */

struct node {
	char *name;
	mode_t mode;              /* type bits + permissions */
	uid_t uid;
	gid_t gid;
	struct timespec atime, mtime, ctime;

	char *data;               /* file contents, or symlink target */
	size_t size;              /* bytes in use */
	size_t cap;               /* bytes allocated */

	struct node *parent;
	struct node *children;    /* directories: head of child list */
	struct node *next;        /* next sibling in parent's list */
	unsigned nsubdirs;        /* directories: number of subdirectories */
};

/* One global instance.  Every callback takes fs.lock first. */
static struct {
	struct node *root;
	pthread_mutex_t lock;
	size_t used_bytes;        /* bytes held by regular files */
	size_t max_bytes;         /* quota */
	unsigned long node_count;
	int mounted;              /* set by minifs_init */
} fs = { .lock = PTHREAD_MUTEX_INITIALIZER };

#define LOCK()   pthread_mutex_lock(&fs.lock)
#define UNLOCK() pthread_mutex_unlock(&fs.lock)

/* ------------------------------------------------------------------ */
/* Node helpers                                                       */
/* ------------------------------------------------------------------ */

static void now(struct timespec *ts)
{
	clock_gettime(CLOCK_REALTIME, ts);
}

static struct node *node_new(const char *name, mode_t mode)
{
	struct node *n = calloc(1, sizeof(*n));
	if (!n)
		return NULL;
	n->name = strdup(name);
	if (!n->name) {
		free(n);
		return NULL;
	}
	n->mode = mode;
	now(&n->atime);
	n->mtime = n->ctime = n->atime;
	fs.node_count++;
	return n;
}

/* Frees one node (not its children) and gives its bytes back to the quota. */
static void node_free(struct node *n)
{
	if (S_ISREG(n->mode))
		fs.used_bytes -= n->size;
	free(n->data);
	free(n->name);
	free(n);
	fs.node_count--;
}

static void node_free_tree(struct node *n)
{
	struct node *c = n->children;
	while (c) {
		struct node *next = c->next;
		node_free_tree(c);
		c = next;
	}
	node_free(n);
}

static struct node *find_child(const struct node *dir, const char *name)
{
	for (struct node *c = dir->children; c; c = c->next)
		if (strcmp(c->name, name) == 0)
			return c;
	return NULL;
}

static void attach(struct node *parent, struct node *n)
{
	n->parent = parent;
	n->next = parent->children;
	parent->children = n;
	if (S_ISDIR(n->mode))
		parent->nsubdirs++;
	now(&parent->mtime);
	parent->ctime = parent->mtime;
}

static void detach(struct node *n)
{
	struct node *p = n->parent;
	struct node **link = &p->children;

	while (*link != n)
		link = &(*link)->next;
	*link = n->next;

	if (S_ISDIR(n->mode))
		p->nsubdirs--;
	now(&p->mtime);
	p->ctime = p->mtime;
	n->parent = NULL;
	n->next = NULL;
}

/* Grow or shrink a regular file.  New bytes are always zero-filled. */
static int node_resize(struct node *n, size_t newsize)
{
	if (newsize == n->size)
		return 0;

	if (newsize < n->size) {
		fs.used_bytes -= n->size - newsize;
		n->size = newsize;
		if (newsize == 0) {
			free(n->data);
			n->data = NULL;
			n->cap = 0;
		}
		return 0;
	}

	size_t grow = newsize - n->size;
	if (grow > fs.max_bytes || fs.used_bytes > fs.max_bytes - grow)
		return -ENOSPC;

	if (newsize > n->cap) {
		size_t cap = n->cap ? n->cap : BLOCK_SIZE;
		while (cap < newsize)
			cap *= 2;
		char *p = realloc(n->data, cap);
		if (!p)
			return -ENOMEM;
		n->data = p;
		n->cap = cap;
	}
	memset(n->data + n->size, 0, grow);
	n->size = newsize;
	fs.used_bytes += grow;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Path resolution                                                    */
/* ------------------------------------------------------------------ */

/* Walk the tree from the root.  Returns 0 or -errno. */
static int lookup(const char *path, struct node **out)
{
	char buf[PATH_MAX];
	char *save = NULL;
	struct node *cur = fs.root;

	if (strlen(path) >= sizeof(buf))
		return -ENAMETOOLONG;
	strcpy(buf, path);

	for (char *tok = strtok_r(buf, "/", &save); tok;
	     tok = strtok_r(NULL, "/", &save)) {
		if (!S_ISDIR(cur->mode))
			return -ENOTDIR;
		cur = find_child(cur, tok);
		if (!cur)
			return -ENOENT;
	}
	*out = cur;
	return 0;
}

/* Split "/a/b/c" into the directory node for "/a/b" and the leaf "c". */
static int resolve_parent(const char *path, struct node **parent, char *leaf)
{
	const char *slash = strrchr(path, '/');
	char dir[PATH_MAX];
	size_t dlen, nlen;
	struct node *p;
	int rc;

	if (!slash || slash[1] == '\0')
		return -EINVAL;

	nlen = strlen(slash + 1);
	if (nlen > NAME_LIMIT)
		return -ENAMETOOLONG;
	memcpy(leaf, slash + 1, nlen + 1);

	dlen = slash - path;
	if (dlen == 0) {
		strcpy(dir, "/");
	} else {
		if (dlen >= sizeof(dir))
			return -ENAMETOOLONG;
		memcpy(dir, path, dlen);
		dir[dlen] = '\0';
	}

	rc = lookup(dir, &p);
	if (rc)
		return rc;
	if (!S_ISDIR(p->mode))
		return -ENOTDIR;
	*parent = p;
	return 0;
}

/* Shared by create / mkdir / symlink. */
static int make_child(const char *path, mode_t mode, const char *target)
{
	struct node *parent, *n;
	char leaf[NAME_LIMIT + 1];
	const struct fuse_context *ctx = fuse_get_context();
	int rc = resolve_parent(path, &parent, leaf);

	if (rc)
		return rc;
	if (find_child(parent, leaf))
		return -EEXIST;

	n = node_new(leaf, mode);
	if (!n)
		return -ENOMEM;
	if (target) {
		n->data = strdup(target);
		if (!n->data) {
			node_free(n);
			return -ENOMEM;
		}
		n->size = n->cap = strlen(target);
	}
	n->uid = ctx->uid;
	n->gid = ctx->gid;
	attach(parent, n);
	return 0;
}

static void fill_stat(const struct node *n, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = n->mode;
	st->st_uid = n->uid;
	st->st_gid = n->gid;
	st->st_nlink = S_ISDIR(n->mode) ? 2 + n->nsubdirs : 1;
	st->st_size = S_ISDIR(n->mode) ? BLOCK_SIZE : (off_t)n->size;
	st->st_blksize = BLOCK_SIZE;
	st->st_blocks = (n->size + 511) / 512;
#ifdef __linux__
	st->st_atim = n->atime;
	st->st_mtim = n->mtime;
	st->st_ctim = n->ctime;
#else
	st->st_atimespec = n->atime;
	st->st_mtimespec = n->mtime;
	st->st_ctimespec = n->ctime;
#endif
}

/* ------------------------------------------------------------------ */
/* FUSE callbacks                                                     */
/* ------------------------------------------------------------------ */

static void *minifs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
	(void)conn;
	/* Correctness first: no attribute/entry caching in the kernel. */
	cfg->entry_timeout = 0;
	cfg->attr_timeout = 0;
	cfg->negative_timeout = 0;
	fs.mounted = 1;
	return NULL;
}

static int minifs_getattr(const char *path, struct stat *st,
			 struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0)
		fill_stat(n, st);
	UNLOCK();
	return rc;
}

static int minifs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
			 off_t off, struct fuse_file_info *fi,
			 enum fuse_readdir_flags flags)
{
	struct node *dir;
	int rc;

	(void)off; (void)fi; (void)flags;
	LOCK();
	rc = lookup(path, &dir);
	if (rc == 0 && !S_ISDIR(dir->mode))
		rc = -ENOTDIR;
	if (rc == 0) {
		filler(buf, ".", NULL, 0, 0);
		filler(buf, "..", NULL, 0, 0);
		for (struct node *c = dir->children; c; c = c->next)
			if (filler(buf, c->name, NULL, 0, 0))
				break;
		now(&dir->atime);
	}
	UNLOCK();
	return rc;
}

static int minifs_mkdir(const char *path, mode_t mode)
{
	int rc;

	LOCK();
	rc = make_child(path, S_IFDIR | (mode & 07777), NULL);
	UNLOCK();
	return rc;
}

static int minifs_create(const char *path, mode_t mode,
			struct fuse_file_info *fi)
{
	int rc;

	(void)fi;
	LOCK();
	rc = make_child(path, S_IFREG | (mode & 07777), NULL);
	UNLOCK();
	return rc;
}

static int minifs_symlink(const char *target, const char *linkpath)
{
	int rc;

	LOCK();
	rc = make_child(linkpath, S_IFLNK | 0777, target);
	UNLOCK();
	return rc;
}

static int minifs_readlink(const char *path, char *buf, size_t size)
{
	struct node *n;
	int rc;

	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && !S_ISLNK(n->mode))
		rc = -EINVAL;
	if (rc == 0 && size > 0) {
		size_t len = n->size < size - 1 ? n->size : size - 1;
		memcpy(buf, n->data, len);
		buf[len] = '\0';
	}
	UNLOCK();
	return rc;
}

static int minifs_unlink(const char *path)
{
	struct node *n;
	int rc;

	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && S_ISDIR(n->mode))
		rc = -EISDIR;
	if (rc == 0) {
		detach(n);
		node_free(n);
	}
	UNLOCK();
	return rc;
}

static int minifs_rmdir(const char *path)
{
	struct node *n;
	int rc;

	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && !S_ISDIR(n->mode))
		rc = -ENOTDIR;
	if (rc == 0 && !n->parent)
		rc = -EBUSY;                 /* the root */
	if (rc == 0 && n->children)
		rc = -ENOTEMPTY;
	if (rc == 0) {
		detach(n);
		node_free(n);
	}
	UNLOCK();
	return rc;
}

static int minifs_rename(const char *from, const char *to, unsigned int flags)
{
	struct node *src, *dstdir, *old;
	char leaf[NAME_LIMIT + 1];
	char *newname;
	size_t flen = strlen(from);
	int rc;

	if (flags & RENAME_EXCHANGE)
		return -EINVAL;              /* not supported */

	LOCK();
	rc = lookup(from, &src);
	if (rc)
		goto out;
	if (!src->parent) {                  /* cannot move the root */
		rc = -EBUSY;
		goto out;
	}
	/* A directory must not be moved into itself. */
	if (S_ISDIR(src->mode) && strncmp(to, from, flen) == 0 &&
	    to[flen] == '/') {
		rc = -EINVAL;
		goto out;
	}
	rc = resolve_parent(to, &dstdir, leaf);
	if (rc)
		goto out;

	old = find_child(dstdir, leaf);
	if (old == src)
		goto out;                    /* same file, nothing to do */
	if (old) {
		if (flags & RENAME_NOREPLACE) {
			rc = -EEXIST;
			goto out;
		}
		if (S_ISDIR(src->mode) && !S_ISDIR(old->mode)) {
			rc = -ENOTDIR;
			goto out;
		}
		if (!S_ISDIR(src->mode) && S_ISDIR(old->mode)) {
			rc = -EISDIR;
			goto out;
		}
		if (S_ISDIR(old->mode) && old->children) {
			rc = -ENOTEMPTY;
			goto out;
		}
	}

	newname = strdup(leaf);              /* allocate before changing anything */
	if (!newname) {
		rc = -ENOMEM;
		goto out;
	}
	if (old) {
		detach(old);
		node_free(old);
	}
	detach(src);
	free(src->name);
	src->name = newname;
	now(&src->ctime);
	attach(dstdir, src);
out:
	UNLOCK();
	return rc;
}

static int minifs_chmod(const char *path, mode_t mode,
		       struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0) {
		n->mode = (n->mode & S_IFMT) | (mode & 07777);
		now(&n->ctime);
	}
	UNLOCK();
	return rc;
}

static int minifs_chown(const char *path, uid_t uid, gid_t gid,
		       struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0) {
		if (uid != (uid_t)-1)
			n->uid = uid;
		if (gid != (gid_t)-1)
			n->gid = gid;
		now(&n->ctime);
	}
	UNLOCK();
	return rc;
}

static int minifs_utimens(const char *path, const struct timespec tv[2],
			 struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0) {
		struct timespec t;
		now(&t);
		if (tv[0].tv_nsec == UTIME_NOW)
			n->atime = t;
		else if (tv[0].tv_nsec != UTIME_OMIT)
			n->atime = tv[0];
		if (tv[1].tv_nsec == UTIME_NOW)
			n->mtime = t;
		else if (tv[1].tv_nsec != UTIME_OMIT)
			n->mtime = tv[1];
		n->ctime = t;
	}
	UNLOCK();
	return rc;
}

static int minifs_truncate(const char *path, off_t size,
			  struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	if (size < 0)
		return -EINVAL;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && S_ISDIR(n->mode))
		rc = -EISDIR;
	if (rc == 0 && !S_ISREG(n->mode))
		rc = -EINVAL;
	if (rc == 0)
		rc = node_resize(n, (size_t)size);
	if (rc == 0) {
		now(&n->mtime);
		n->ctime = n->mtime;
	}
	UNLOCK();
	return rc;
}

static int minifs_open(const char *path, struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && S_ISDIR(n->mode))
		rc = -EISDIR;
	/* libfuse3 passes O_TRUNC to open() (atomic_o_trunc), so we must
	 * empty the file here; the kernel does not send a separate truncate. */
	if (rc == 0 && S_ISREG(n->mode) && (fi->flags & O_TRUNC)) {
		rc = node_resize(n, 0);
		now(&n->mtime);
		n->ctime = n->mtime;
	}
	UNLOCK();
	return rc;
}

static int minifs_read(const char *path, char *buf, size_t size, off_t off,
		      struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && S_ISDIR(n->mode))
		rc = -EISDIR;
	if (rc == 0) {
		if (off < 0 || (size_t)off >= n->size) {
			rc = 0;                  /* EOF */
		} else {
			size_t len = n->size - (size_t)off;
			if (len > size)
				len = size;
			memcpy(buf, n->data + off, len);
			now(&n->atime);
			rc = (int)len;
		}
	}
	UNLOCK();
	return rc;
}

static int minifs_write(const char *path, const char *buf, size_t size,
		       off_t off, struct fuse_file_info *fi)
{
	struct node *n;
	int rc;

	(void)fi;
	if (off < 0 || (size_t)off + size < size)
		return -EFBIG;
	LOCK();
	rc = lookup(path, &n);
	if (rc == 0 && S_ISDIR(n->mode))
		rc = -EISDIR;
	if (rc == 0 && size > 0) {
		size_t end = (size_t)off + size;
		/* Writing past EOF creates a hole, filled with zeros. */
		if (end > n->size)
			rc = node_resize(n, end);
		if (rc == 0) {
			memcpy(n->data + off, buf, size);
			now(&n->mtime);
			n->ctime = n->mtime;
			rc = (int)size;
		}
	}
	UNLOCK();
	return rc;
}

static int minifs_statfs(const char *path, struct statvfs *sv)
{
	size_t free_bytes;

	(void)path;
	LOCK();
	free_bytes = fs.max_bytes > fs.used_bytes ?
		     fs.max_bytes - fs.used_bytes : 0;
	memset(sv, 0, sizeof(*sv));
	sv->f_bsize = sv->f_frsize = BLOCK_SIZE;
	sv->f_blocks = fs.max_bytes / BLOCK_SIZE;
	sv->f_bfree = sv->f_bavail = free_bytes / BLOCK_SIZE;
	sv->f_files = MAX_INODES;
	sv->f_ffree = fs.node_count < MAX_INODES ?
		      MAX_INODES - fs.node_count : 0;
	sv->f_namemax = NAME_LIMIT;
	UNLOCK();
	return 0;
}

static const struct fuse_operations minifs_ops = {
	.init     = minifs_init,
	.getattr  = minifs_getattr,
	.readdir  = minifs_readdir,
	.mkdir    = minifs_mkdir,
	.rmdir    = minifs_rmdir,
	.create   = minifs_create,
	.open     = minifs_open,
	.read     = minifs_read,
	.write    = minifs_write,
	.truncate = minifs_truncate,
	.unlink   = minifs_unlink,
	.rename   = minifs_rename,
	.symlink  = minifs_symlink,
	.readlink = minifs_readlink,
	.chmod    = minifs_chmod,
	.chown    = minifs_chown,
	.utimens  = minifs_utimens,
	.statfs   = minifs_statfs,
};

/* ------------------------------------------------------------------ */
/* Image file: save / load                                            */
/*                                                                    */
/* Layout: magic, then the tree in pre-order.  Each node is a fixed   */
/* record, followed by its name, its data, and then its children.     */
/* Integers are stored in host byte order, so an image is only        */
/* portable between machines of the same architecture.                */
/* ------------------------------------------------------------------ */

struct disk_rec {
	uint32_t mode, uid, gid;
	uint32_t name_len, nchildren;
	uint64_t data_len;
	int64_t  atime_s, atime_ns;
	int64_t  mtime_s, mtime_ns;
	int64_t  ctime_s, ctime_ns;
};

static int save_node(FILE *f, const struct node *n)
{
	struct disk_rec r;
	uint32_t count = 0;

	for (const struct node *c = n->children; c; c = c->next)
		count++;

	memset(&r, 0, sizeof(r));
	r.mode = n->mode;
	r.uid = n->uid;
	r.gid = n->gid;
	r.name_len = strlen(n->name);
	r.nchildren = count;
	r.data_len = n->size;
	r.atime_s = n->atime.tv_sec;  r.atime_ns = n->atime.tv_nsec;
	r.mtime_s = n->mtime.tv_sec;  r.mtime_ns = n->mtime.tv_nsec;
	r.ctime_s = n->ctime.tv_sec;  r.ctime_ns = n->ctime.tv_nsec;

	if (fwrite(&r, sizeof(r), 1, f) != 1)
		return -1;
	if (r.name_len && fwrite(n->name, 1, r.name_len, f) != r.name_len)
		return -1;
	if (n->size && fwrite(n->data, 1, n->size, f) != n->size)
		return -1;
	for (const struct node *c = n->children; c; c = c->next)
		if (save_node(f, c) < 0)
			return -1;
	return 0;
}

/* Write to "<path>.tmp" first, then rename, so a crash never leaves a
 * half-written image behind. */
static int save_image(const char *path)
{
	char tmp[PATH_MAX];
	FILE *f;
	int ok;

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return -1;
	f = fopen(tmp, "wb");
	if (!f)
		return -1;
	ok = fwrite(IMAGE_MAGIC, 1, strlen(IMAGE_MAGIC), f) == strlen(IMAGE_MAGIC)
	     && save_node(f, fs.root) == 0;
	ok = (fclose(f) == 0) && ok;
	if (!ok || rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static struct node *load_node(FILE *f, int depth)
{
	struct disk_rec r;
	char name[NAME_LIMIT + 1];
	struct node *n;

	if (depth > MAX_DEPTH || fread(&r, sizeof(r), 1, f) != 1)
		return NULL;
	if (r.name_len > NAME_LIMIT ||
	    (r.name_len && fread(name, 1, r.name_len, f) != r.name_len))
		return NULL;
	name[r.name_len] = '\0';

	/* Refuse images that do not fit the configured quota. */
	if (S_ISREG(r.mode) &&
	    (r.data_len > fs.max_bytes ||
	     fs.used_bytes > fs.max_bytes - r.data_len))
		return NULL;

	n = node_new(name, r.mode);
	if (!n)
		return NULL;
	n->uid = r.uid;
	n->gid = r.gid;
	n->atime.tv_sec = r.atime_s;  n->atime.tv_nsec = r.atime_ns;
	n->mtime.tv_sec = r.mtime_s;  n->mtime.tv_nsec = r.mtime_ns;
	n->ctime.tv_sec = r.ctime_s;  n->ctime.tv_nsec = r.ctime_ns;

	if (r.data_len) {
		if (r.data_len > SIZE_MAX / 2 || !(n->data = malloc(r.data_len)) ||
		    fread(n->data, 1, r.data_len, f) != r.data_len)
			goto fail;
		n->size = n->cap = r.data_len;
		if (S_ISREG(n->mode))
			fs.used_bytes += n->size;
	}
	for (uint32_t i = 0; i < r.nchildren; i++) {
		struct node *c = load_node(f, depth + 1);
		if (!c)
			goto fail;
		attach(n, c);
	}
	return n;
fail:
	node_free_tree(n);
	return NULL;
}

/* Returns 1 if an image was loaded, 0 if the file does not exist, -1 on error. */
static int load_image(const char *path)
{
	char magic[sizeof(IMAGE_MAGIC)] = { 0 };
	size_t mlen = strlen(IMAGE_MAGIC);
	struct node *root;
	FILE *f = fopen(path, "rb");

	if (!f)
		return errno == ENOENT ? 0 : -1;
	if (fread(magic, 1, mlen, f) != mlen || memcmp(magic, IMAGE_MAGIC, mlen)) {
		fclose(f);
		return -1;
	}
	root = load_node(f, 0);
	fclose(f);
	if (!root || !S_ISDIR(root->mode)) {
		if (root)
			node_free_tree(root);
		return -1;
	}
	node_free_tree(fs.root);             /* drop the empty default root */
	fs.root = root;
	return 1;
}

/* ------------------------------------------------------------------ */
/* Command line                                                       */
/* ------------------------------------------------------------------ */

struct options {
	char *image;
	unsigned long maxsize_mb;
	int show_help;
};

#define OPT(t, p, v) { t, offsetof(struct options, p), v }

static const struct fuse_opt opt_spec[] = {
	OPT("image=%s",   image, 0),
	OPT("maxsize=%lu", maxsize_mb, 0),
	OPT("-h",         show_help, 1),
	OPT("--help",     show_help, 1),
	FUSE_OPT_END
};

/* Make the image path absolute and expand a leading "~/".  This matters
 * because fuse_main() changes the working directory to "/" when it goes
 * to the background, so a relative path would be saved in the wrong place.
 * (The shell does not expand "~" after "image=", so we do it here.) */
static char *absolute_image_path(const char *p)
{
	char cwd[PATH_MAX];
	const char *base = NULL;
	char *out;

	if (strncmp(p, "~/", 2) == 0 && getenv("HOME")) {
		base = getenv("HOME");
		p += 2;
	} else if (p[0] != '/') {
		if (!getcwd(cwd, sizeof(cwd)))
			return NULL;
		base = cwd;
	}
	if (!base)
		return strdup(p);
	out = malloc(strlen(base) + strlen(p) + 2);
	if (out)
		sprintf(out, "%s/%s", base, p);
	return out;
}

/* Check at start-up that the image can be saved later, instead of
 * finding out on unmount and losing the session's data. */
static int image_dir_writable(const char *path)
{
	char dir[PATH_MAX];
	size_t len = strrchr(path, '/') - path;    /* path is absolute */

	if (len == 0)
		len = 1;                             /* the image is in "/" */
	if (len >= sizeof(dir))
		return 0;
	memcpy(dir, path, len);
	dir[len] = '\0';
	return access(dir, W_OK) == 0;
}

static void usage(const char *prog)
{
	printf("usage: %s [options] MOUNTPOINT\n\n"
	       "minifs options (pass with -o, comma separated):\n"
	       "    -o maxsize=MB    capacity limit in megabytes (default 64)\n"
	       "    -o image=FILE    load the tree from FILE at start and save\n"
	       "                     it back on unmount\n\n", prog);
}

int main(int argc, char *argv[])
{
	struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
	struct options opts = { .maxsize_mb = 64 };
	int ret = 1;

	if (fuse_opt_parse(&args, &opts, opt_spec, NULL) == -1)
		goto out;
	if (opts.show_help) {
		usage(argv[0]);
		fuse_opt_add_arg(&args, "--help");
		args.argv[0][0] = '\0';
	}
	/* Let the kernel enforce the permission bits we store (chmod 000,
	 * chown by a normal user, ...).  Without this anything goes. */
	fuse_opt_add_arg(&args, "-odefault_permissions");

	if (opts.maxsize_mb == 0 || opts.maxsize_mb > (1ul << 20)) {
		fprintf(stderr, "minifs: maxsize must be between 1 and %lu MB\n",
			1ul << 20);
		goto out;
	}
	fs.max_bytes = (size_t)opts.maxsize_mb << 20;

	fs.root = node_new("", S_IFDIR | 0755);
	if (!fs.root) {
		fprintf(stderr, "minifs: out of memory\n");
		goto out;
	}
	fs.root->uid = getuid();
	fs.root->gid = getgid();

	if (opts.image) {
		char *abs = absolute_image_path(opts.image);
		int r;

		if (!abs) {
			fprintf(stderr, "minifs: bad image path '%s'\n", opts.image);
			goto out;
		}
		free(opts.image);
		opts.image = abs;
		if (!image_dir_writable(opts.image)) {
			fprintf(stderr, "minifs: cannot save image '%s': "
				"directory missing or not writable\n", opts.image);
			goto out;
		}
		r = load_image(opts.image);
		if (r < 0) {
			fprintf(stderr, "minifs: cannot load image '%s'\n",
				opts.image);
			goto out;
		}
		if (r == 1)
			fprintf(stderr, "minifs: loaded %lu entries from %s\n",
				fs.node_count, opts.image);
	}

	ret = fuse_main(args.argc, args.argv, &minifs_ops, NULL);

	/* Only save if we actually mounted; otherwise a failed mount would
	 * overwrite a good image with an empty tree. */
	if (opts.image && fs.mounted) {
		if (save_image(opts.image) < 0) {
			fprintf(stderr, "minifs: failed to save image '%s'\n",
				opts.image);
			ret = ret ? ret : 1;
		}
	}

out:
	if (fs.root)
		node_free_tree(fs.root);
	fuse_opt_free_args(&args);
	free(opts.image);
	return ret;
}
