#include <linux/fs.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include "vtfs.h"
#include "http.h"

#define VTFS_READ_CHUNK 4096
#define VTFS_WRITE_CHUNK 4096

struct vtfs_handle {
    u64 session_id;
    u64 id;
};

static int vtfs_open(struct inode *inode, struct file *file) {
    const char *token = vtfs_token(inode->i_sb);
    char session_id[24];
    char inode_id[24];
    char response[8];
    size_t received = 0;
    int64_t status;
    struct vtfs_sb_info *info = inode->i_sb->s_fs_info;
    struct vtfs_handle *handle;

    handle = kmalloc(sizeof(*handle),GFP_KERNEL);
    if (!handle) {
        return -ENOMEM;
    }

    mutex_lock(&info->session_lock);
    if (vtfs_session_lost(inode->i_sb)) {
        mutex_unlock(&info->session_lock);
        kfree(handle);
        return -ESTALE;
    }
    handle->session_id = info->session_id;
    snprintf(session_id,sizeof(session_id),"%llu",(unsigned long long)handle->session_id);
    snprintf(inode_id,sizeof(inode_id),"%llu",(unsigned long long)inode->i_ino);
    status = vtfs_http_call(token,"open",response,sizeof(response),&received,2,"session",session_id,"inode",inode_id);
    mutex_unlock(&info->session_lock);
    if (status != 0) {
        kfree(handle);
        return status > 0 ? -(int)status : (int)status;
    }

    if (received != sizeof(response)) {
        kfree(handle);
        return -EIO;
    }

    handle->id = get_unaligned_le64(response);

    if (handle->id == 0) {
        kfree(handle);
        return -EIO;
    }

    file->private_data = handle;
    return 0;
}

static int vtfs_release(struct inode *inode, struct file *file) {
    const char *token = vtfs_token(inode->i_sb);
    struct vtfs_handle *handle = file->private_data;
    char session_id[24];
    char handle_id[24];
    char response[1];
    size_t received = 0;
    int64_t status;

    if (!handle) {
        return 0;
    }
    snprintf(session_id, sizeof(session_id), "%llu",(unsigned long long)handle->session_id);
    snprintf(handle_id, sizeof(handle_id), "%llu", (unsigned long long)handle->id);

     status = vtfs_http_call(token, "close",response, sizeof(response), &received,2, "session", session_id,"handle", handle_id);
    if (status != 0 || received != 0) {
        pr_err("vtfs: failed to close handle %llu, status=%lld\n",(unsigned long long)handle->id, (long long)status);
    }

    kfree(handle);
    file->private_data = NULL;

    return 0;
}

static ssize_t vtfs_read(struct file *file, char __user *buf, size_t count, loff_t *ppos) {
    struct inode *inode = file_inode(file);
    const char *token = vtfs_token(inode->i_sb);
    char inode_id[24],offset[24],length[24];
    char *response;
    size_t received = 0;
    int64_t status;

    if (vtfs_session_lost(inode->i_sb))
        return -ESTALE;

    if (*ppos < 0) {
        return -EINVAL;
    }

    if (count ==0) {
        return 0;
    }

    if (count > VTFS_READ_CHUNK) {
        count = VTFS_READ_CHUNK;
    }

    response = kmalloc(count, GFP_KERNEL);
    if (!response) {
        return -ENOMEM;
    }
    
    snprintf(inode_id,sizeof(inode_id),"%lu",inode->i_ino);
    snprintf(offset,sizeof(offset),"%lld",(long long)*ppos);
    snprintf(length, sizeof(length), "%zu",count);

    status  = vtfs_http_call(token,"read",response,count,&received,3,"inode",inode_id,"offset",offset,"length",length);
    

    if (status != 0) {
        kfree(response);
        return status > 0 ? -(int)status : (int)status;
    }

    if (copy_to_user(buf,response,received)) {
        kfree(response);
        return -EFAULT;
    }

    *ppos +=received;
    if (received)
        file_accessed(file);
    kfree(response);
    return received;
    
}

static ssize_t vtfs_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos) {

    struct inode *inode = file_inode(file);
    const char *token = vtfs_token(inode->i_sb);
    struct timespec64 now;
    char *data;
    size_t size;
    loff_t offset;
    int64_t status;
    char path[256];
    char response[12];
    size_t received = 0;
    bool append = file->f_flags & O_APPEND;
    int path_length;

    if (vtfs_session_lost(inode->i_sb))
        return -ESTALE;

    if (*ppos < 0) {
        return -EINVAL;
    }

    if (count == 0) {
        return 0;
    }

    size = min_t(size_t, count, VTFS_WRITE_CHUNK);

    data = kmalloc(size,GFP_KERNEL);
    if (!data) {
        return -ENOMEM;
    }

    if (copy_from_user(data,buf,size)) {
        kfree(data);
        return -EFAULT;
    }

    inode_lock(inode);

    offset = append ? i_size_read(inode) : *ppos;

    if (offset < 0 || offset > S64_MAX - size) {
        inode_unlock(inode);
        kfree(data);
        return -EFBIG;
    }

    path_length = snprintf(path, sizeof(path),
         "/api/write?token=%s&inode=%lu&offset=%lld&append=%s",
         token, inode->i_ino, (long long)(append ? 0 : offset),
         append ? "true" : "false");
    if (path_length < 0 || path_length >= sizeof(path)) {
        inode_unlock(inode);
        kfree(data);
        return -ENAMETOOLONG;
    }

    status = vtfs_http_post(path, data, size, response, sizeof(response), &received);

    if (status == 0 && (received != sizeof(response) ||
                        get_unaligned_le32(response) != size))
        status = -EIO;


    if (status != 0) {
        inode_unlock(inode);
        kfree(data);
        return status > 0 ? -(int)status : (ssize_t)status;
    }

    *ppos = get_unaligned_le64(response + sizeof(u32));
    if (*ppos > i_size_read(inode)) {
        i_size_write(inode, *ppos);
    }
    now = inode_set_ctime_current(inode);
    inode_set_mtime_to_ts(inode,now);
    inode_unlock(inode);
    kfree(data);
    return size;
}

static loff_t vtfs_llseek(struct file *file, loff_t offset, int whence) {
    struct inode *inode = file_inode(file);
    int error;

    if (vtfs_session_lost(inode->i_sb))
        return -ESTALE;

    if (whence == SEEK_END) {
        inode_lock(inode);
        error = vtfs_refresh_inode(inode);
        inode_unlock(inode);
        if (error)
            return error;
    }
    return generic_file_llseek(file, offset, whence);
}

const struct file_operations vtfs_file_ops = {
    .owner = THIS_MODULE,
    .llseek = vtfs_llseek,
    .read = vtfs_read,
    .write = vtfs_write,
    .open = vtfs_open,
    .release = vtfs_release,
};