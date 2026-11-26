#include "http.h"
#include <linux/net.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <net/sock.h>
#include <net/net_namespace.h>

const char *SERVER_IP = "192.168.252.1";
const int SERVER_PORT = 8080;

static int vtfs_send_all(struct socket *sock, const void *data, size_t size);

static int fill_request(struct kvec *vec, const char *token, const char *method,
                        size_t arg_size, va_list args) {
  const size_t capacity = 2048 + 64;
  char *request = kmalloc(capacity, GFP_KERNEL);
  size_t used;
  int n;

  if (!request)
    return -ENOMEM;

  n = snprintf(request, capacity, "GET /api/%s?token=%s", method, token);
  if (n < 0 || n >= capacity)
    goto too_long;
  used = n;

  for (size_t i = 0; i < arg_size; i++) {
    const char *key = va_arg(args, const char *);
    const char *value = va_arg(args, const char *);
    n = snprintf(request + used, capacity - used, "&%s=%s", key, value);
    if (n < 0 || n >= capacity - used)
      goto too_long;
    used += n;
  }

  n = snprintf(request + used, capacity - used,
               " HTTP/1.1\r\nHost:%s\r\nConnection: close\r\n\r\n", SERVER_IP);
  if (n < 0 || n >= capacity - used)
    goto too_long;

  vec->iov_base = request;
  vec->iov_len = used + n;
  return 0;

too_long:
  kfree(request);
  return -ENAMETOOLONG;
}

static int receive_all(struct socket *sock, char *buffer, size_t buffer_size) {
  struct msghdr hdr;
  struct kvec vec;

  int read = 0;

  while (read < buffer_size) {
    memset(&hdr, 0, sizeof(struct msghdr));
    memset(&vec, 0, sizeof(struct kvec));
    vec.iov_base = buffer + read;
    vec.iov_len = buffer_size - read;
    int ret = kernel_recvmsg(sock, &hdr, &vec, 1, vec.iov_len, 0);
    if (ret == 0) {
      break;
    } else if (ret < 0) {
      return ret;
    }
    read += ret;
  }

  return read;
}

static int64_t parse_http_response(char *raw_response, size_t raw_response_size,
                            char *response, size_t response_size, size_t *response_length) {
  char *headers, *line, *body;
  unsigned int length = 0;
  bool have_length = false;
  u64 status;

  raw_response[raw_response_size] = '\0';
  body = strstr(raw_response, "\r\n\r\n");
  if (!body)
    return -EIO;
  *body = '\0';
  body += 4;
  headers = raw_response;
  line = strsep(&headers, "\r\n");
  if (!line || (strncmp(line, "HTTP/1.1 200", 12) &&
                strncmp(line, "HTTP/1.0 200", 12)) ||
      (line[12] && line[12] != ' '))
    return -EIO;

  while ((line = strsep(&headers, "\r\n")) != NULL) {
    if (!strncasecmp(line, "Content-Length:", 15)) {
      if (have_length || kstrtouint(skip_spaces(line + 15), 10, &length))
        return -EIO;
      have_length = true;
    }
  }

  if (!have_length || length < sizeof(u64))
    return -EIO;
  if (length - sizeof(u64) > response_size)
    return -ENOSPC;
  if (length != raw_response_size - (body - raw_response))
    return -EIO;

  status = get_unaligned_le64(body);
  if (status > MAX_ERRNO)
    return -EIO;
  if (status)
    return status;

  length -= sizeof(u64);
  memcpy(response, body + sizeof(u64), length);
  *response_length = length;
  return 0;
}

int64_t vtfs_http_call(const char *token, const char *method,
                            char *response_buffer, size_t buffer_size, size_t *response_length,
                            size_t arg_size, ...) {
  
  *response_length = 0;
  struct socket *sock;
  int64_t error;

  error = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP, &sock);
  if (error < 0) {
    return error;
  }

  sock->sk->sk_sndtimeo = 10 * HZ;
  sock->sk->sk_rcvtimeo = 10 * HZ;

  struct sockaddr_in s_addr = {.sin_family = AF_INET,
                               .sin_addr = {.s_addr = in_aton(SERVER_IP)},
                               .sin_port = htons(SERVER_PORT)};

  error = kernel_connect(sock, (struct sockaddr *)&s_addr,
                         sizeof(struct sockaddr_in), 0);
  if (error != 0) {

    sock_release(sock);
    return error;
  }

  struct kvec kvec;
  va_list args;
  va_start(args, arg_size);
  error = fill_request(&kvec, token, method, arg_size, args);
  va_end(args);

  if (error != 0) {
    kernel_sock_shutdown(sock, SHUT_RDWR);
    sock_release(sock);
    return error;
  }

  error = vtfs_send_all(sock, kvec.iov_base, kvec.iov_len);
  kfree(kvec.iov_base);

  if (error < 0) {
    kernel_sock_shutdown(sock, SHUT_RDWR);
    sock_release(sock);
    return error;
  }

  size_t raw_buffer_size = buffer_size + 1024; // add 1KB for HTTP headers
  char *raw_response_buffer = kvmalloc(raw_buffer_size + 1, GFP_KERNEL);
  if (raw_response_buffer == 0) {
    kernel_sock_shutdown(sock, SHUT_RDWR);
    sock_release(sock);
    return -ENOMEM;
  }
  int read_bytes = receive_all(sock, raw_response_buffer, raw_buffer_size);

  kernel_sock_shutdown(sock, SHUT_RDWR);
  sock_release(sock);

  if (read_bytes < 0) {
    kvfree(raw_response_buffer);
    return read_bytes;
  }

  error = parse_http_response(raw_response_buffer, read_bytes, response_buffer,
                              buffer_size,response_length);

  kvfree(raw_response_buffer);
  return error;
}

static int vtfs_send_all(struct socket *sock, const void *data, size_t size) {
  size_t sent = 0;

  while (sent < size) {
    struct kvec vec = {
      .iov_base = (char *)data + sent,
      .iov_len = size - sent
    };
    struct msghdr msg = {0};
    int ret = kernel_sendmsg(sock,&msg,&vec,1,vec.iov_len);
    if (ret <= 0) {
      return ret < 0 ? ret : -EIO;
    }
    sent += ret;
  }
  return 0;
}

int vtfs_http_post(const char *path, const void *body, size_t body_size,
                   char *response, size_t response_size, size_t *received)
{
  struct socket *sock;
  struct sockaddr_in addr = {
    .sin_family = AF_INET,
    .sin_addr.s_addr = in_aton(SERVER_IP),
    .sin_port = htons(SERVER_PORT)
  };

  char *request;
  char *raw_response;
  size_t raw_size;
  int header_size, read_bytes, error;
  int64_t status;

  *received = 0;

  request = kmalloc(1024, GFP_KERNEL);
  if (!request)
    return -ENOMEM;

  header_size = snprintf(request, 1024,
                         "POST %s HTTP/1.1\r\n"
                         "Host: %s:%d\r\n"
                         "Content-Type: application/octet-stream\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n\r\n",
                         path, SERVER_IP, SERVER_PORT, body_size);

  if (header_size < 0 || header_size >= 1024) {
    kfree(request);
    return -ENAMETOOLONG;
  }

  error = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP, &sock);
  if (error < 0) {
    kfree(request);
    return error;
  }

  sock->sk->sk_sndtimeo = 10 * HZ;
  sock->sk->sk_rcvtimeo = 10 * HZ;

  error = kernel_connect(sock, (struct sockaddr *)&addr, sizeof(addr), 0);
  if (error < 0)
    goto out_socket;

  error = vtfs_send_all(sock, request, header_size);
  if (error < 0)
    goto out_socket;

  if (body_size > 0) {
    if (!body) {
      error = -EINVAL;
      goto out_socket;
    }

    error = vtfs_send_all(sock, body, body_size);
    if (error < 0)
      goto out_socket;
  }

  raw_size = response_size + 1024;
  raw_response = kmalloc(raw_size + 1, GFP_KERNEL);
  if (!raw_response) {
    error = -ENOMEM;
    goto out_socket;
  }

  read_bytes = receive_all(sock, raw_response, raw_size);
  if (read_bytes <= 0) {
    error = read_bytes < 0 ? read_bytes : -EIO;
    goto out_response;
  }

  status = parse_http_response(raw_response, read_bytes, response,
                               response_size, received);

  if (status > 0)
    error = -(int)status;
  else if (status < 0)
    error = (int)status;
  else
    error = 0;

out_response:
  kfree(raw_response);

out_socket:
  kfree(request);
  kernel_sock_shutdown(sock, SHUT_RDWR);
  sock_release(sock);

  return error;
}



void encode(const char *src, char *dst) {
  while (*src != '\0') {
    if ((*src >= '0' && *src <= '9') || (*src >= 'a' && *src <= 'z') ||
        (*src >= 'A' && *src <= 'Z')) {
      *dst = *src;
      dst++;
    } else {
      sprintf(dst, "%%%02X", (unsigned char)*src);
      dst += 3;
    }
    src++;
  }
  *dst = '\0';
}
