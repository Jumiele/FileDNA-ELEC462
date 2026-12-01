#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <openssl/evp.h>
#include "filedna.h"

int sha256_file(const char *path, char *hex_out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        close(fd);
        if (ctx) EVP_MD_CTX_free(ctx);
        return -1;
    }
    unsigned char buf[65536];
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0) EVP_DigestUpdate(ctx, buf, (size_t)r);
    close(fd);
    if (r < 0) { EVP_MD_CTX_free(ctx); return -1; }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_DigestFinal_ex(ctx, md, &len);
    EVP_MD_CTX_free(ctx);
    for (unsigned i = 0; i < len; i++) sprintf(hex_out + i * 2, "%02x", md[i]);
    hex_out[len * 2] = 0;
    return 0;
}

int sha256_buf(const void *data, size_t len, char *hex_out) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        if (ctx) EVP_MD_CTX_free(ctx);
        return -1;
    }
    EVP_DigestUpdate(ctx, data, len);
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    EVP_DigestFinal_ex(ctx, md, &n);
    EVP_MD_CTX_free(ctx);
    for (unsigned i = 0; i < n; i++) sprintf(hex_out + i * 2, "%02x", md[i]);
    hex_out[n * 2] = 0;
    return 0;
}
