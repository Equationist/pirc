#ifndef _EMB_CRYPTO_HASH_H
#define _EMB_CRYPTO_HASH_H
int crypto_hash(unsigned char *out, const unsigned char *in,
                unsigned long long inlen);
#endif
