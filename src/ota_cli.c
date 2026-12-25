#define _GNU_SOURCE
#include "ota_crypto_net.h"
#include "ota_manager.h"
#include "sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_usage(const char* prog) {
    printf("Usage:\n");
    printf("  %s init  --ota-root dir --state-dir dir [--ver-a v] [--ver-b v]\n", prog);
    printf("  %s apply --ota-root dir --state-dir dir --version v --artifact path [--sha256 hex]\n", prog);
    printf("  %s stage --ota-root dir --state-dir dir --version v --artifact path [--sha256 hex]\n", prog);
    printf("  %s sha256 path\n", prog);
    printf("  %s download --url url --out path [--ca-cert pem] [--retries N]\n", prog);
    printf("  %s verify --file path --pubkey pem --sig path [--sha256 hex]\n", prog);
    printf("  %s patch-stage --ota-root dir --state-dir dir --version v --patch path --pubkey pem --sig path [--sha256 hex]\n", prog);
    printf("  %s full-update --ota-root dir --state-dir dir --version v --url url --work-dir dir --pubkey pem --sig path [--ca-cert pem] [--sha256 hex] [--is-patch]\n", prog);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 0;
    }

    if (strcmp(argv[1], "sha256") == 0 && argc >= 3) {
        char hex[65];
        if (sha256_file_hex(argv[2], hex) != 0) return 1;
        printf("%s\n", hex);
        return 0;
    }

    if (strcmp(argv[1], "init") == 0) {
        const char* ota_root = "./ota_slots";
        const char* state_dir = "./ota_state";
        const char* va = "1.0.0";
        const char* vb = "0.0.0";
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
            else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
            else if (strcmp(argv[i], "--ver-a") == 0 && i + 1 < argc) va = argv[++i];
            else if (strcmp(argv[i], "--ver-b") == 0 && i + 1 < argc) vb = argv[++i];
        }
        return ota_state_init(ota_root, state_dir, va, vb) == 0 ? 0 : 1;
    }

    if (strcmp(argv[1], "apply") == 0 || strcmp(argv[1], "stage") == 0) {
        int is_stage = (strcmp(argv[1], "stage") == 0);
        const char* ota_root = "./ota_slots";
        const char* state_dir = "./ota_state";
        const char* ver = NULL;
        const char* art = NULL;
        const char* sha = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
            else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
            else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) ver = argv[++i];
            else if (strcmp(argv[i], "--artifact") == 0 && i + 1 < argc) art = argv[++i];
            else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) sha = argv[++i];
        }
        if (!ver) {
            fprintf(stderr, "Missing --version\n");
            return 1;
        }
        int rc = is_stage
                     ? ota_stage_update(ota_root, state_dir, ver, art, sha)
                     : ota_apply_update(ota_root, state_dir, ver, art, sha);
        return rc == 0 ? 0 : 2;
    }

    if (strcmp(argv[1], "download") == 0) {
        OtaDownloadOptions opts;
        memset(&opts, 0, sizeof(opts));
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) opts.url = argv[++i];
            else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) opts.dst_path = argv[++i];
            else if (strcmp(argv[i], "--ca-cert") == 0 && i + 1 < argc) opts.ca_cert_path = argv[++i];
            else if (strcmp(argv[i], "--retries") == 0 && i + 1 < argc) opts.max_retries = atoi(argv[++i]);
        }
        if (!opts.url || !opts.dst_path) {
            fprintf(stderr, "Missing --url or --out\n");
            return 1;
        }
        OtaDownloadStats st;
        int rc = ota_download_resume(&opts, &st);
        if (rc != 0) return 2;
        printf("[ota_cli] download OK: bytes=%lu resumed=%lu range=%d http=%ld\n",
               (unsigned long)st.total_bytes, (unsigned long)st.resumed_from_bytes,
               st.used_range_resume, st.http_code);
        return 0;
    }

    if (strcmp(argv[1], "verify") == 0) {
        const char* file_path = NULL;
        const char* pubkey = NULL;
        const char* sig = NULL;
        const char* sha = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) file_path = argv[++i];
            else if (strcmp(argv[i], "--pubkey") == 0 && i + 1 < argc) pubkey = argv[++i];
            else if (strcmp(argv[i], "--sig") == 0 && i + 1 < argc) sig = argv[++i];
            else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) sha = argv[++i];
        }
        if (!file_path || !pubkey || !sig) {
            fprintf(stderr, "Missing --file, --pubkey, or --sig\n");
            return 1;
        }
        return ota_verify_artifact_strict(file_path, sha, pubkey, sig, 1) == 0 ? 0 : 2;
    }

    if (strcmp(argv[1], "patch-stage") == 0) {
        const char* ota_root = "./ota_slots";
        const char* state_dir = "./ota_state";
        const char* ver = NULL;
        const char* patch = NULL;
        const char* pubkey = NULL;
        const char* sig = NULL;
        const char* sha = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
            else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
            else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) ver = argv[++i];
            else if (strcmp(argv[i], "--patch") == 0 && i + 1 < argc) patch = argv[++i];
            else if (strcmp(argv[i], "--pubkey") == 0 && i + 1 < argc) pubkey = argv[++i];
            else if (strcmp(argv[i], "--sig") == 0 && i + 1 < argc) sig = argv[++i];
            else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) sha = argv[++i];
        }
        if (!ver || !patch || !pubkey || !sig) {
            fprintf(stderr, "Missing required arguments for patch-stage\n");
            return 1;
        }
        return ota_stage_verified_update(ota_root, state_dir, ver, NULL, patch, sha, pubkey, sig) == 0 ? 0 : 2;
    }

    if (strcmp(argv[1], "full-update") == 0) {
        const char* ota_root = "./ota_slots";
        const char* state_dir = "./ota_state";
        const char* work_dir = "/tmp/ota_dl";
        const char* ver = NULL;
        const char* url = NULL;
        const char* pubkey = NULL;
        const char* sig = NULL;
        const char* ca_cert = NULL;
        const char* sha = NULL;
        int is_patch = 0;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
            else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
            else if (strcmp(argv[i], "--work-dir") == 0 && i + 1 < argc) work_dir = argv[++i];
            else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) ver = argv[++i];
            else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) url = argv[++i];
            else if (strcmp(argv[i], "--pubkey") == 0 && i + 1 < argc) pubkey = argv[++i];
            else if (strcmp(argv[i], "--sig") == 0 && i + 1 < argc) sig = argv[++i];
            else if (strcmp(argv[i], "--ca-cert") == 0 && i + 1 < argc) ca_cert = argv[++i];
            else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) sha = argv[++i];
            else if (strcmp(argv[i], "--is-patch") == 0) is_patch = 1;
        }
        if (!ver || !url || !pubkey || !sig) {
            fprintf(stderr, "Missing required arguments for full-update\n");
            return 1;
        }
        if (ota_mkdir_p(work_dir) != 0) return 2;
        char dl_path[560];
        snprintf(dl_path, sizeof(dl_path), "%s/ota_pkg_%s.bin", work_dir, is_patch ? "patch" : "full");

        OtaDownloadOptions opts;
        memset(&opts, 0, sizeof(opts));
        opts.url = url;
        opts.dst_path = dl_path;
        opts.ca_cert_path = ca_cert;
        OtaDownloadStats st;
        if (ota_download_resume(&opts, &st) != 0) return 3;

        int rc = ota_stage_verified_update(ota_root, state_dir, ver,
                                           is_patch ? NULL : dl_path,
                                           is_patch ? dl_path : NULL,
                                           sha, pubkey, sig);
        if (rc != 0) {
            unlink(dl_path);
            return 4;
        }
        return 0;
    }

    fprintf(stderr, "Unknown command: %s\n", argv[1]);
    return 1;
}
