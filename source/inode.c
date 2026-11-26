#include <linux/fs.h>
#include <linux/module.h>
#include <linux/err.h>
#include <linux/uidgid.h>
#include "http.h"
#include "vtfs.h"

static const struct inode_operations vtfs_file_inode_ops;

struct inode *vtfs_get_inode(struct super_block *sb, u64 id, u8 type, u32 permissions, u64 size, u32 link_count) {
    struct inode *inode;
    struct timespec64 now;
    if (type != VTFS_FILE && type != VTFS_DIRECTORY) {
        return ERR_PTR(-EIO);
    }
    
    inode = iget_locked(sb,id);
    if (!inode) {
        return ERR_PTR(-ENOMEM);
    }
    if (!(inode->i_state & I_NEW)) {
        int error;

        inode_lock(inode);
        error = vtfs_refresh_inode(inode);
        inode_unlock(inode);
        if (error) {
            iput(inode);
            return ERR_PTR(error);
        }
        return inode;
    }
    inode_init_owner(&nop_mnt_idmap,inode,NULL, (type == VTFS_DIRECTORY ? S_IFDIR : S_IFREG) | (permissions & 07777));
    
    inode->i_uid = KUIDT_INIT(VTFS_DEFAULT_UID);
    inode->i_gid = KGIDT_INIT(VTFS_DEFAULT_GID);
    inode->i_ino = id;
    i_size_write(inode, size);

    if (type == VTFS_DIRECTORY) {
        inode->i_op = &vtfs_dir_inode_ops;
        inode->i_fop = &vtfs_dir_file_ops;
        set_nlink(inode,link_count);
    } else {
        inode->i_fop = &vtfs_file_ops;
        inode->i_op = &vtfs_file_inode_ops;
        set_nlink(inode,link_count);
    }

    now = inode_set_ctime_current(inode);
    inode_set_atime_to_ts(inode,now);
    inode_set_mtime_to_ts(inode,now);

    unlock_new_inode(inode);
    return inode;
}

int vtfs_refresh_inode(struct inode *inode) {
    char id[24], response[VTFS_INODE_INFO_SIZE];
    size_t received;
    int64_t status;

    if (vtfs_session_lost(inode->i_sb))
        return -ESTALE;

    snprintf(id, sizeof(id), "%lu", inode->i_ino);
    status = vtfs_http_call(vtfs_token(inode->i_sb), "stat", response,
                            sizeof(response), &received, 1, "inode", id);
    if (status)
        return status > 0 ? -(int)status : (int)status;
    if (received != sizeof(response) || get_unaligned_le64(response) != inode->i_ino ||
        response[8] != (S_ISDIR(inode->i_mode) ? VTFS_DIRECTORY : VTFS_FILE))
        return -EIO;

    i_size_write(inode, get_unaligned_le64(response + 13));
    set_nlink(inode, get_unaligned_le32(response + 21));
    return 0;
}

int vtfs_getattr(struct mnt_idmap *idmap, const struct path *path,
                 struct kstat *stat, u32 request_mask, unsigned int flags) {
    struct inode *inode = d_inode(path->dentry);
    int error;

    inode_lock(inode);
    error = vtfs_refresh_inode(inode);
    if (!error)
        generic_fillattr(idmap, request_mask, inode, stat);
    inode_unlock(inode);
    return error;
}

static int vtfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr) {
    struct inode *inode = d_inode(dentry);
    int error;
    char path[256];
    char response[1];
    size_t received = 0;
    if (vtfs_session_lost(inode->i_sb))
        return -ESTALE;

    error = setattr_prepare(idmap,dentry,attr);
    if (error) {
        return error;
    }

    if (attr->ia_valid & ATTR_SIZE) {
        if (attr->ia_size < 0) {
            return -EINVAL;
        }
        error = snprintf(path, sizeof(path),
             "/api/truncate?token=%s&inode=%lu&size=%lld",
             vtfs_token(inode->i_sb),
             inode->i_ino, (long long)attr->ia_size);
        if (error < 0 || error >= sizeof(path))
            return -ENAMETOOLONG;

        error = vtfs_http_post(path, NULL, 0, response, sizeof(response), &received);

        if (error) {
            return error;
        }
        if (received != 0)
            return -EIO;
    }
    
    return simple_setattr(idmap,dentry,attr);
}

static const struct inode_operations vtfs_file_inode_ops = {
    .setattr = vtfs_setattr,
    .getattr = vtfs_getattr,
};