#ifndef RK3576_OTA_CRYPTO_NET_H_
#define RK3576_OTA_CRYPTO_NET_H_

#include <stddef.h>
#include <stdint.h>

#define OTA_ED25519_SIG_BYTES 64U

typedef struct OtaDownloadOptions {
    const char* url;                 /* HTTPS (or HTTP for local test) URL */
    const char* dst_path;            /* Final output file path (uses <dst_path>.part during download) */
    const char* ca_cert_path;        /* Optional CA cert PEM for TLS verification */
    long        connect_timeout_sec; /* Default 10s */
    long        total_timeout_sec;   /* Default 120s */
    int         max_retries;         /* Default 3 */
} OtaDownloadOptions;

typedef struct OtaDownloadStats {
    uint64_t resumed_from_bytes;
    uint64_t bytes_written;
    uint64_t total_bytes;
    long     http_code;
    int      used_range_resume;
    int      attempts;
} OtaDownloadStats;

/* Download artifact with libcurl HTTPS + HTTP Range resume (<dst_path>.part).
 * On completion: fsync(.part) -> atomic rename(.part -> dst_path) -> fsync(parent_dir).
 * Returns 0 on success, -ENOTSUP if built without HAVE_CURL, or negative error code. */
int ota_download_resume(const OtaDownloadOptions* opts, OtaDownloadStats* stats);

/* Verify a file's Ed25519 signature using OpenSSL EVP_DigestVerify.
 * pubkey_pem_path: standard PEM public key file (BEGIN PUBLIC KEY).
 * sig_path: 64-byte raw binary Ed25519 signature OR 128-char hex signature file.
 * Returns 0 if signature is valid, -ENOTSUP if built without HAVE_OPENSSL, or <0 on failure. */
int ota_verify_ed25519_file(const char* file_path, const char* pubkey_pem_path,
                            const char* sig_path);

/* Strict artifact verification: checks SHA-256 (if expected_sha256_hex provided) AND
 * Ed25519 signature (if pubkey_pem_path & sig_path provided; at least Ed25519 required
 * when require_ed25519 != 0).
 * On ANY failure: immediately unlink(file_path) to discard corrupt/tampered artifact
 * and emit an audit log line. Never leaves untrusted files behind. */
int ota_verify_artifact_strict(const char* file_path,
                               const char* expected_sha256_hex,
                               const char* pubkey_pem_path,
                               const char* sig_path,
                               int require_ed25519);

/* Apply binary delta using external `bspatch` via fork+execvp (no shell injection).
 * Produces `new_file` from `old_file` + `patch_file`, then fsyncs `new_file`. */
int ota_apply_bspatch(const char* old_file, const char* new_file, const char* patch_file);

/* Full verified staging pipeline:
 * 1. Reject blacklisted version early (before touching slots).
 * 2. If patch_file != NULL: synthesize candidate binary in <ota_root>/.tmp_patch/ via bspatch
 *    against <ota_root>/current/app; otherwise use full_artifact.
 * 3. Strictly verify candidate binary with SHA-256 + Ed25519 (unlink on failure + audit log).
 * 4. Stage into inactive A/B slot with file fsync + slot dir fsync + ota_staged.bin fsync. */
int ota_stage_verified_update(const char* ota_root,
                              const char* state_dir,
                              const char* new_version,
                              const char* full_artifact,
                              const char* patch_file,
                              const char* expected_sha256_hex,
                              const char* pubkey_pem_path,
                              const char* sig_path);

#endif /* RK3576_OTA_CRYPTO_NET_H_ */
