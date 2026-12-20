#ifndef RK3576_SHA256_H_
#define RK3576_SHA256_H_

#include <stddef.h>
#include <stdint.h>

void sha256_bytes(const uint8_t* data, size_t len, uint8_t out_hash[32]);
int sha256_file_hex(const char* path, char out_hex[65]);

#endif /* RK3576_SHA256_H_ */
