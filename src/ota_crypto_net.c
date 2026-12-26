#define _GNU_SOURCE
#include "ota_crypto_net.h"
#include "ota_manager.h"
#include "sha256.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef HAVE_CURL
#include <curl/curl.h>
#endif

#ifdef HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#endif

#ifdef HAVE_CURL
static int fsync_parent_dir_of(const char* file_path) {
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", file_path);
    char* dir = dirname(copy);
    return ota_fsync_dir(dir);
}

typedef struct CurlWriteCtx {
    FILE*    fp;
    uint64_t written;
    int      io_err;
} CurlWriteCtx;

static size_t curl_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    CurlWriteCtx* ctx = (CurlWriteCtx*)userdata;
    size_t total = size * nmemb;
    if (!ctx || !ctx->fp || total == 0) return 0;
    size_t n = fwrite(ptr, 1, total, ctx->fp);
    ctx->written += (uint64_t)n;
    if (n != total) {
        ctx->io_err = errno ? errno : EIO;
    }
    return n;
}
#endif

int ota_download_resume(const OtaDownloadOptions* opts, OtaDownloadStats* stats) {
    if (stats) memset(stats, 0, sizeof(*stats));
    if (!opts || !opts->url || !opts->url[0] || !opts->dst_path || !opts->dst_path[0]) {
        return -EINVAL;
    }

#ifndef HAVE_CURL
    fprintf(stderr, "[ota-net] ERROR: built without libcurl (ENABLE_CURL=OFF); refusing silent downgrade\n");
    return -ENOTSUP;
#else
    char part_path[560];
    int pn = snprintf(part_path, sizeof(part_path), "%s.part", opts->dst_path);
    if (pn < 0 || (size_t)pn >= sizeof(part_path)) return -ENAMETOOLONG;

    long conn_to = (opts->connect_timeout_sec > 0) ? opts->connect_timeout_sec : 10L;
    long tot_to = (opts->total_timeout_sec > 0) ? opts->total_timeout_sec : 120L;
    int max_retries = (opts->max_retries > 0) ? opts->max_retries : 3;

    int rc = -EIO;
    for (int attempt = 1; attempt <= max_retries; ++attempt) {
        if (stats) stats->attempts = attempt;

        struct stat st;
        uint64_t existing = 0ULL;
        if (stat(part_path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            existing = (uint64_t)st.st_size;
        }

        FILE* fp = fopen(part_path, existing > 0ULL ? "ab" : "wb");
        if (!fp) {
            fprintf(stderr, "[ota-net] ERROR: fopen(%s) failed: %s\n", part_path, strerror(errno));
            return -errno;
        }

        CURL* curl = curl_easy_init();
        if (!curl) {
            fclose(fp);
            return -ENOMEM;
        }

        CurlWriteCtx wctx;
        memset(&wctx, 0, sizeof(wctx));
        wctx.fp = fp;

        curl_easy_setopt(curl, CURLOPT_URL, opts->url);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 0L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, conn_to);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, tot_to);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        if (opts->ca_cert_path && opts->ca_cert_path[0]) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, opts->ca_cert_path);
        }
        if (existing > 0ULL) {
            curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)existing);
        }

        CURLcode cres = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        curl_easy_cleanup(curl);

        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);

        if (stats) {
            stats->http_code = http_code;
            stats->bytes_written += wctx.written;
        }

        /* Handle 206 Partial Content (resumed) or 200 OK (fresh full download). */
        if (cres == CURLE_OK && wctx.io_err == 0) {
            if (existing > 0ULL && http_code == 206L) {
                if (stats) {
                    stats->resumed_from_bytes = existing;
                    stats->used_range_resume = 1;
                }
                rc = 0;
                break;
            }
            if (existing == 0ULL && (http_code == 200L || http_code == 0L)) {
                rc = 0;
                break;
            }
            if (existing > 0ULL && http_code == 200L) {
                /* Server ignored Range and sent full body; truncate and retry cleanly once. */
                fprintf(stderr,
                        "[ota-net] WARN: server returned HTTP 200 on Range request; restarting clean download\n");
                unlink(part_path);
                continue;
            }
            if (existing > 0ULL && http_code == 416L) {
                /* Already complete or invalid offset; verify via clean retry if needed. */
                fprintf(stderr,
                        "[ota-net] WARN: HTTP 416 at offset %lu; resetting .part for clean retry\n",
                        (unsigned long)existing);
                unlink(part_path);
                continue;
            }
        }

        fprintf(stderr,
                "[ota-net] WARN: attempt %d/%d failed (curl=%d '%s' http=%ld resumed=%lu wrote=%lu)\n",
                attempt, max_retries, (int)cres, curl_easy_strerror(cres), http_code,
                (unsigned long)existing, (unsigned long)wctx.written);
        if (attempt < max_retries) {
            usleep(200000); /* 200ms backoff before resume retry */
        }
    }

    if (rc != 0) {
        fprintf(stderr, "[ota-net] ERROR: download failed after %d attempts: %s\n",
                max_retries, opts->url);
        return rc;
    }

    struct stat final_st;
    if (stat(part_path, &final_st) != 0) return -errno;
    if (stats) stats->total_bytes = (uint64_t)final_st.st_size;

    if (rename(part_path, opts->dst_path) != 0) {
        fprintf(stderr, "[ota-net] ERROR: rename(%s -> %s) failed: %s\n",
                part_path, opts->dst_path, strerror(errno));
        return -errno;
    }
    (void)fsync_parent_dir_of(opts->dst_path);

    fprintf(stderr,
            "[ota-net] downloaded %s -> %s (total=%luB resumed=%luB range_used=%d http=%ld)\n",
            opts->url, opts->dst_path,
            (unsigned long)final_st.st_size,
            stats ? (unsigned long)stats->resumed_from_bytes : 0UL,
            stats ? stats->used_range_resume : 0,
            stats ? stats->http_code : 0L);
    return 0;
#endif
}

#ifdef HAVE_OPENSSL
static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int load_ed25519_sig(const char* sig_path, uint8_t sig_out[OTA_ED25519_SIG_BYTES]) {
    FILE* fp = fopen(sig_path, "rb");
    if (!fp) return -errno;
    uint8_t buf[256];
    size_t n = fread(buf, 1, sizeof(buf), fp);
    fclose(fp);

    if (n == OTA_ED25519_SIG_BYTES) {
        memcpy(sig_out, buf, OTA_ED25519_SIG_BYTES);
        return 0;
    }

    /* Strip trailing whitespace and check for 128-char hex signature. */
    while (n > 0 && isspace(buf[n - 1])) --n;
    if (n == OTA_ED25519_SIG_BYTES * 2U) {
        for (size_t i = 0; i < OTA_ED25519_SIG_BYTES; ++i) {
            int hi = hex_nibble((char)buf[2 * i]);
            int lo = hex_nibble((char)buf[2 * i + 1]);
            if (hi < 0 || lo < 0) return -EINVAL;
            sig_out[i] = (uint8_t)((hi << 4) | lo);
        }
        return 0;
    }
    return -EINVAL;
}
#endif

int ota_verify_ed25519_file(const char* file_path, const char* pubkey_pem_path,
                            const char* sig_path) {
    if (!file_path || !pubkey_pem_path || !sig_path) return -EINVAL;

#ifndef HAVE_OPENSSL
    fprintf(stderr, "[ota-audit] ERROR: built without OpenSSL (ENABLE_OPENSSL=OFF); refusing unverified artifact\n");
    return -ENOTSUP;
#else
    uint8_t sig[OTA_ED25519_SIG_BYTES];
    if (load_ed25519_sig(sig_path, sig) != 0) {
        fprintf(stderr, "[ota-audit] REJECTED: invalid Ed25519 signature file %s\n", sig_path);
        return -EINVAL;
    }

    FILE* kfp = fopen(pubkey_pem_path, "r");
    if (!kfp) {
        fprintf(stderr, "[ota-audit] REJECTED: cannot open Ed25519 pubkey %s: %s\n",
                pubkey_pem_path, strerror(errno));
        return -errno;
    }
    EVP_PKEY* pkey = PEM_read_PUBKEY(kfp, NULL, NULL, NULL);
    fclose(kfp);
    if (!pkey) {
        fprintf(stderr, "[ota-audit] REJECTED: failed to parse Ed25519 pubkey %s\n", pubkey_pem_path);
        return -EINVAL;
    }

    if (EVP_PKEY_base_id(pkey) != EVP_PKEY_ED25519) {
        fprintf(stderr, "[ota-audit] REJECTED: pubkey %s is not Ed25519\n", pubkey_pem_path);
        EVP_PKEY_free(pkey);
        return -EINVAL;
    }

    /* Ed25519 EVP_DigestVerify requires one-shot message buffer (no streaming update). */
    FILE* dfp = fopen(file_path, "rb");
    if (!dfp) {
        fprintf(stderr, "[ota-audit] REJECTED: cannot open artifact %s: %s\n",
                file_path, strerror(errno));
        EVP_PKEY_free(pkey);
        return -errno;
    }
    if (fseek(dfp, 0, SEEK_END) != 0) {
        fclose(dfp);
        EVP_PKEY_free(pkey);
        return -EIO;
    }
    long fsz = ftell(dfp);
    if (fsz < 0 || fsz > (64L * 1024L * 1024L)) {
        fclose(dfp);
        EVP_PKEY_free(pkey);
        return -EFBIG;
    }
    rewind(dfp);

    size_t data_len = (size_t)fsz;
    uint8_t* data = (uint8_t*)malloc(data_len > 0 ? data_len : 1U);
    if (!data) {
        fclose(dfp);
        EVP_PKEY_free(pkey);
        return -ENOMEM;
    }
    if (data_len > 0 && fread(data, 1, data_len, dfp) != data_len) {
        free(data);
        fclose(dfp);
        EVP_PKEY_free(pkey);
        return -EIO;
    }
    fclose(dfp);

    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    if (!mctx) {
        free(data);
        EVP_PKEY_free(pkey);
        return -ENOMEM;
    }

    int verified = 0;
    if (EVP_DigestVerifyInit(mctx, NULL, NULL, NULL, pkey) == 1 &&
        EVP_DigestVerify(mctx, sig, OTA_ED25519_SIG_BYTES, data, data_len) == 1) {
        verified = 1;
    }

    EVP_MD_CTX_free(mctx);
    free(data);
    EVP_PKEY_free(pkey);

    if (!verified) {
        fprintf(stderr, "[ota-audit] REJECTED: Ed25519 signature verification FAILED for %s\n",
                file_path);
        return -EACCES;
    }
    fprintf(stderr, "[ota-audit] VERIFIED: Ed25519 signature OK for %s (%zu bytes)\n",
            file_path, data_len);
    return 0;
#endif
}

int ota_verify_artifact_strict(const char* file_path,
                               const char* expected_sha256_hex,
                               const char* pubkey_pem_path,
                               const char* sig_path,
                               int require_ed25519) {
    if (!file_path || !file_path[0]) return -EINVAL;

    if (expected_sha256_hex && expected_sha256_hex[0]) {
        char actual[65];
        if (sha256_file_hex(file_path, actual) != 0 ||
            strcmp(actual, expected_sha256_hex) != 0) {
            fprintf(stderr,
                    "[ota-audit] REJECTED & DISCARDED: SHA-256 mismatch for %s (expected=%s actual=%s)\n",
                    file_path, expected_sha256_hex, actual);
            unlink(file_path);
            return -EBADMSG;
        }
        fprintf(stderr, "[ota-audit] VERIFIED: SHA-256 OK for %s (%s)\n", file_path, actual);
    }

    if (require_ed25519 || (pubkey_pem_path && pubkey_pem_path[0]) || (sig_path && sig_path[0])) {
        if (!pubkey_pem_path || !pubkey_pem_path[0] || !sig_path || !sig_path[0]) {
            fprintf(stderr,
                    "[ota-audit] REJECTED & DISCARDED: missing Ed25519 pubkey or signature for %s\n",
                    file_path);
            unlink(file_path);
            return -EINVAL;
        }
        int rc = ota_verify_ed25519_file(file_path, pubkey_pem_path, sig_path);
        if (rc != 0) {
            fprintf(stderr,
                    "[ota-audit] DISCARDED untrusted artifact after Ed25519 failure: %s\n",
                    file_path);
            unlink(file_path);
            return rc;
        }
    }

    return 0;
}

int ota_apply_bspatch(const char* old_file, const char* new_file, const char* patch_file) {
    if (!old_file || !new_file || !patch_file) return -EINVAL;

    struct stat st_old, st_patch;
    if (stat(old_file, &st_old) != 0 || stat(patch_file, &st_patch) != 0) {
        fprintf(stderr, "[ota-patch] ERROR: missing old_file (%s) or patch_file (%s)\n",
                old_file, patch_file);
        return -ENOENT;
    }

    unlink(new_file);
    pid_t pid = fork();
    if (pid < 0) return -errno;
    if (pid == 0) {
        char* const args[] = {
            (char*)"bspatch",
            (char*)old_file,
            (char*)new_file,
            (char*)patch_file,
            NULL
        };
        execvp("bspatch", args);
        fprintf(stderr, "[ota-patch] ERROR: execvp(bspatch) failed: %s\n", strerror(errno));
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return -errno;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "[ota-patch] ERROR: bspatch failed (status=%d exit=%d)\n",
                status, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        unlink(new_file);
        return -EIO;
    }

    int fd = open(new_file, O_RDONLY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    (void)chmod(new_file, 0755);
    fprintf(stderr, "[ota-patch] bspatch synthesized %s from %s + %s\n",
            new_file, old_file, patch_file);
    return 0;
}

int ota_stage_verified_update(const char* ota_root,
                              const char* state_dir,
                              const char* new_version,
                              const char* full_artifact,
                              const char* patch_file,
                              const char* expected_sha256_hex,
                              const char* pubkey_pem_path,
                              const char* sig_path) {
    if (!ota_root || !state_dir || !new_version || !new_version[0]) return -EINVAL;
    if (!full_artifact && !patch_file) return -EINVAL;

    OtaStateRecord rec;
    if (ota_state_load(state_dir, &rec) != 0) {
        fprintf(stderr, "[ota-audit] REJECTED: cannot load OTA state from %s\n", state_dir);
        return -1;
    }
    if (ota_is_blacklisted(&rec, new_version)) {
        fprintf(stderr, "[ota-audit] REJECTED: version '%s' is BLACKLISTED\n", new_version);
        return -2;
    }

    char tmp_dir[512];
    char cand_path[600];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/.tmp_stage", ota_root);
    if (ota_mkdir_p(tmp_dir) != 0) return -EIO;
    snprintf(cand_path, sizeof(cand_path), "%s/app_cand.%ld", tmp_dir, (long)getpid());

    const char* verify_target = cand_path;
    int cleanup_cand = 1;

    if (patch_file && patch_file[0]) {
        char base_bin[560];
        snprintf(base_bin, sizeof(base_bin), "%s/current/app", ota_root);
        int prc = ota_apply_bspatch(base_bin, cand_path, patch_file);
        if (prc != 0) {
            unlink(cand_path);
            return prc;
        }
    } else {
        /* Copy full artifact into temporary staging file so verification failure discards temp copy. */
        int in_fd = open(full_artifact, O_RDONLY);
        if (in_fd < 0) return -errno;
        int out_fd = open(cand_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
        if (out_fd < 0) {
            close(in_fd);
            return -errno;
        }
        uint8_t buf[4096];
        ssize_t n;
        while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
                if (w < 0) {
                    if (errno == EINTR) continue;
                    close(in_fd);
                    close(out_fd);
                    unlink(cand_path);
                    return -errno;
                }
                off += w;
            }
        }
        close(in_fd);
        fsync(out_fd);
        close(out_fd);
    }

    int vrc = ota_verify_artifact_strict(verify_target, expected_sha256_hex,
                                         pubkey_pem_path, sig_path, 1);
    if (vrc != 0) {
        if (cleanup_cand) unlink(cand_path);
        return vrc;
    }

    int src = ota_stage_update(ota_root, state_dir, new_version, verify_target, expected_sha256_hex);
    if (cleanup_cand) unlink(cand_path);
    return src;
}
