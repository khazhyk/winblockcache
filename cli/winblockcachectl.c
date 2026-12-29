/*
 * winblockcache - Windows User-Mode Management CLI (winblockcachectl.exe)
 *
 * Communicates with the winblockcache.sys KMDF filter driver over
 * \\.\WinBlockCacheCtl using the IOCTLs defined in dmcache_ioctl.h.
 *
 * Commands:
 *   winblockcachectl list
 *   winblockcachectl status [--id <id>]
 *   winblockcachectl create --origin <D:|\Device\...> --cache <dev> --meta <dev>
 *                     [--block-size <KB>] [--mode writethrough|writeback|passthrough]
 *                     [--policy smq|cleaner] [--format]
 *   winblockcachectl destroy --id <id> [--force]
 *   winblockcachectl set-mode --id <id> --mode <writethrough|writeback|passthrough>
 *   winblockcachectl set-policy --id <id> --policy <smq|cleaner>
 *   winblockcachectl flush --id <id> [--max-blocks <N>]
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "dmcache_ioctl.h"

static const wchar_t *mode_to_str(dmc_u32 mode) {
    switch (mode) {
    case DMC_MODE_WRITETHROUGH: return L"writethrough";
    case DMC_MODE_WRITEBACK:    return L"writeback";
    case DMC_MODE_PASSTHROUGH:  return L"passthrough";
    default:                    return L"unknown";
    }
}

static const wchar_t *policy_to_str(dmc_u32 policy) {
    switch (policy) {
    case DMC_POLICY_SMQ:     return L"smq";
    case DMC_POLICY_CLEANER: return L"cleaner";
    default:                 return L"unknown";
    }
}

static int parse_mode(const wchar_t *s, dmc_u32 *out) {
    if (_wcsicmp(s, L"writethrough") == 0 || _wcsicmp(s, L"wt") == 0) {
        *out = DMC_MODE_WRITETHROUGH;
        return 1;
    }
    if (_wcsicmp(s, L"writeback") == 0 || _wcsicmp(s, L"wb") == 0) {
        *out = DMC_MODE_WRITEBACK;
        return 1;
    }
    if (_wcsicmp(s, L"passthrough") == 0 || _wcsicmp(s, L"pt") == 0) {
        *out = DMC_MODE_PASSTHROUGH;
        return 1;
    }
    return 0;
}

static int parse_policy(const wchar_t *s, dmc_u32 *out) {
    if (_wcsicmp(s, L"smq") == 0) {
        *out = DMC_POLICY_SMQ;
        return 1;
    }
    if (_wcsicmp(s, L"cleaner") == 0) {
        *out = DMC_POLICY_CLEANER;
        return 1;
    }
    return 0;
}

/*
 * Resolves a DOS drive letter (e.g., "D:" or "\\.\D:") into its NT device path
 * (e.g., "\Device\HarddiskVolume3"). If input already begins with "\Device\",
 * copies it verbatim.
 */
static int resolve_nt_path(const wchar_t *input, dmc_u16 out_path[DMC_MAX_PATH_CHARS]) {
    wchar_t dosName[16];
    wchar_t target[DMC_MAX_PATH_CHARS];

    if (_wcsnicmp(input, L"\\Device\\", 8) == 0) {
        wcsncpy_s((wchar_t *)out_path, DMC_MAX_PATH_CHARS, input, _TRUNCATE);
        return 1;
    }

    if (wcslen(input) >= 2 && input[1] == L':' && (input[2] == L'\0' || input[2] == L'\\')) {
        dosName[0] = input[0];
        dosName[1] = L':';
        dosName[2] = L'\0';
    } else if (_wcsnicmp(input, L"\\\\.\\", 4) == 0 && wcslen(input) >= 6 && input[5] == L':') {
        dosName[0] = input[4];
        dosName[1] = L':';
        dosName[2] = L'\0';
    } else {
        wcsncpy_s((wchar_t *)out_path, DMC_MAX_PATH_CHARS, input, _TRUNCATE);
        return 1;
    }

    if (QueryDosDeviceW(dosName, target, DMC_MAX_PATH_CHARS) == 0) {
        fwprintf(stderr, L"Error: failed to resolve DOS device '%ls' (Win32 error %lu)\n",
                 dosName, GetLastError());
        return 0;
    }

    wcsncpy_s((wchar_t *)out_path, DMC_MAX_PATH_CHARS, target, _TRUNCATE);
    return 1;
}

static HANDLE open_ctl_device(void) {
    HANDLE h = CreateFileW(
        DMC_CTL_USER_PATH_W,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"Error: cannot open %ls (Win32 error %lu). Is winblockcache.sys loaded and are you running as Administrator?\n",
                 DMC_CTL_USER_PATH_W, GetLastError());
    }
    return h;
}

static void print_status(const dmc_ioctl_status_resp_t *st) {
    double total_reads = (double)(st->stats.read_hits + st->stats.read_misses);
    double total_writes = (double)(st->stats.write_hits + st->stats.write_misses);
    double read_hr = (total_reads > 0.0) ? (100.0 * (double)st->stats.read_hits / total_reads) : 0.0;
    double write_hr = (total_writes > 0.0) ? (100.0 * (double)st->stats.write_hits / total_writes) : 0.0;

    wprintf(L"Instance #%u [%ls]\n", st->instance_id, st->active ? L"ACTIVE" : L"PASSTHROUGH (UNBOUND)");
    wprintf(L"  Origin Device : %ls\n", (const wchar_t *)st->origin_device_path);
    if (!st->active) {
        return;
    }
    wprintf(L"  Cache Device  : %ls\n", (const wchar_t *)st->cache_device_path);
    wprintf(L"  Meta Device   : %ls\n", (const wchar_t *)st->meta_device_path);
    wprintf(L"  Mode / Policy : %ls / %ls\n", mode_to_str(st->stats.mode), policy_to_str(st->stats.policy));
    wprintf(L"  Block Size    : %u KiB\n", st->stats.block_size / 1024U);
    wprintf(L"  Occupancy     : %u / %u cache blocks (%u dirty)\n",
            st->stats.used_blocks, st->stats.cache_blocks, st->stats.dirty_blocks);
    wprintf(L"  Reads         : %llu hits / %llu misses (%.2f%% hit rate)\n",
            (unsigned long long)st->stats.read_hits,
            (unsigned long long)st->stats.read_misses,
            read_hr);
    wprintf(L"  Writes        : %llu hits / %llu misses (%.2f%% hit rate)\n",
            (unsigned long long)st->stats.write_hits,
            (unsigned long long)st->stats.write_misses,
            write_hr);
    wprintf(L"  Migrations    : %llu promotions, %llu demotions, %llu writebacks, %llu discards\n",
            (unsigned long long)st->stats.promotions,
            (unsigned long long)st->stats.demotions,
            (unsigned long long)st->stats.writebacks,
            (unsigned long long)st->stats.discards);
    wprintf(L"  Metadata      : %llu commits (crash_recovered=%u)\n",
            (unsigned long long)st->stats.metadata_commits,
            st->stats.recovered_from_crash);
}

static int cmd_list_or_status(HANDLE h, int filter_id, int verbose) {
    dmc_ioctl_list_resp_t listResp;
    DWORD returned = 0;
    dmc_u32 i;

    if (filter_id > 0) {
        dmc_ioctl_status_req_t req = { (dmc_u32)filter_id, 0 };
        dmc_ioctl_status_resp_t resp;
        if (!DeviceIoControl(h, IOCTL_DMC_QUERY_STATUS, &req, sizeof(req),
                             &resp, sizeof(resp), &returned, NULL)) {
            fwprintf(stderr, L"Error: IOCTL_DMC_QUERY_STATUS failed (error %lu)\n", GetLastError());
            return 1;
        }
        print_status(&resp);
        return 0;
    }

    if (!DeviceIoControl(h, IOCTL_DMC_LIST_INSTANCES, NULL, 0,
                         &listResp, sizeof(listResp), &returned, NULL)) {
        fwprintf(stderr, L"Error: IOCTL_DMC_LIST_INSTANCES failed (error %lu)\n", GetLastError());
        return 1;
    }

    if (listResp.count == 0) {
        wprintf(L"No filtered storage volumes found.\n");
        return 0;
    }

    for (i = 0; i < listResp.count; ++i) {
        dmc_ioctl_status_req_t req = { listResp.instance_ids[i], 0 };
        dmc_ioctl_status_resp_t resp;
        if (DeviceIoControl(h, IOCTL_DMC_QUERY_STATUS, &req, sizeof(req),
                            &resp, sizeof(resp), &returned, NULL)) {
            if (verbose) {
                print_status(&resp);
            } else {
                wprintf(L"  #%u  %-12ls  %ls\n",
                        resp.instance_id,
                        resp.active ? mode_to_str(resp.stats.mode) : L"unbound",
                        (const wchar_t *)resp.origin_device_path);
            }
        }
    }
    return 0;
}

static void print_usage(void) {
    wprintf(L"winblockcache control utility (winblockcachectl)\n\n"
            L"Usage:\n"
            L"  winblockcachectl list\n"
            L"  winblockcachectl status [--id <id>]\n"
            L"  winblockcachectl create --origin <D:|\\Device\\...> --cache <dev> --meta <dev>\n"
            L"                    [--block-size <KB>] [--mode writethrough|writeback|passthrough]\n"
            L"                    [--policy smq|cleaner] [--format]\n"
            L"  winblockcachectl destroy --id <id> [--force]\n"
            L"  winblockcachectl set-mode --id <id> --mode <writethrough|writeback|passthrough>\n"
            L"  winblockcachectl set-policy --id <id> --policy <smq|cleaner>\n"
            L"  winblockcachectl flush --id <id> [--max-blocks <N>]\n");
}

int wmain(int argc, wchar_t **argv) {
    HANDLE h;
    int rc = 0;

    if (argc < 2) {
        print_usage();
        return 1;
    }

    h = open_ctl_device();
    if (h == INVALID_HANDLE_VALUE) {
        return 1;
    }

    if (_wcsicmp(argv[1], L"list") == 0) {
        rc = cmd_list_or_status(h, 0, 0);
    } else if (_wcsicmp(argv[1], L"status") == 0) {
        int id = 0;
        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--id") == 0 && i + 1 < argc) {
                id = _wtoi(argv[++i]);
            }
        }
        rc = cmd_list_or_status(h, id, 1);
    } else if (_wcsicmp(argv[1], L"create") == 0) {
        dmc_ioctl_create_req_t req;
        dmc_ioctl_create_resp_t resp;
        DWORD returned = 0;
        const wchar_t *origin = NULL, *cache = NULL, *meta = NULL;

        ZeroMemory(&req, sizeof(req));
        req.abi_version = DMC_IOCTL_ABI_VERSION;
        req.block_size = DMC_DEFAULT_BLOCK_SIZE;
        req.mode = DMC_MODE_WRITETHROUGH;
        req.policy = DMC_POLICY_SMQ;

        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--origin") == 0 && i + 1 < argc) origin = argv[++i];
            else if (_wcsicmp(argv[i], L"--cache") == 0 && i + 1 < argc) cache = argv[++i];
            else if (_wcsicmp(argv[i], L"--meta") == 0 && i + 1 < argc) meta = argv[++i];
            else if (_wcsicmp(argv[i], L"--block-size") == 0 && i + 1 < argc) {
                req.block_size = (dmc_u32)_wtoi(argv[++i]) * 1024U;
            } else if (_wcsicmp(argv[i], L"--mode") == 0 && i + 1 < argc) {
                if (!parse_mode(argv[++i], &req.mode)) {
                    fwprintf(stderr, L"Error: invalid mode\n");
                    CloseHandle(h);
                    return 1;
                }
            } else if (_wcsicmp(argv[i], L"--policy") == 0 && i + 1 < argc) {
                if (!parse_policy(argv[++i], &req.policy)) {
                    fwprintf(stderr, L"Error: invalid policy\n");
                    CloseHandle(h);
                    return 1;
                }
            } else if (_wcsicmp(argv[i], L"--format") == 0) {
                req.format_metadata = 1U;
            }
        }

        if (!origin || !cache || !meta) {
            fwprintf(stderr, L"Error: --origin, --cache, and --meta are required\n");
            CloseHandle(h);
            return 1;
        }
        if (!resolve_nt_path(origin, req.origin_device_path) ||
            !resolve_nt_path(cache, req.cache_device_path) ||
            !resolve_nt_path(meta, req.meta_device_path)) {
            CloseHandle(h);
            return 1;
        }

        if (!DeviceIoControl(h, IOCTL_DMC_CREATE_CACHE, &req, sizeof(req),
                             &resp, sizeof(resp), &returned, NULL)) {
            fwprintf(stderr, L"Error: IOCTL_DMC_CREATE_CACHE failed (error %lu)\n", GetLastError());
            rc = 1;
        } else {
            wprintf(L"Attached dm-cache instance #%u (origin=%llu blocks, cache=%u blocks, recovered=%u)\n",
                    resp.instance_id, (unsigned long long)resp.origin_blocks,
                    resp.cache_blocks, resp.recovered_from_crash);
        }
    } else if (_wcsicmp(argv[1], L"destroy") == 0) {
        dmc_ioctl_destroy_req_t req = { 0, 0 };
        DWORD returned = 0;
        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--id") == 0 && i + 1 < argc) req.instance_id = (dmc_u32)_wtoi(argv[++i]);
            else if (_wcsicmp(argv[i], L"--force") == 0) req.force = 1U;
        }
        if (!DeviceIoControl(h, IOCTL_DMC_DESTROY_CACHE, &req, sizeof(req), NULL, 0, &returned, NULL)) {
            fwprintf(stderr, L"Error: IOCTL_DMC_DESTROY_CACHE failed (error %lu)\n", GetLastError());
            rc = 1;
        } else {
            wprintf(L"Detached dm-cache instance #%u\n", req.instance_id);
        }
    } else if (_wcsicmp(argv[1], L"set-mode") == 0) {
        dmc_ioctl_set_mode_req_t req = { 0, 0 };
        DWORD returned = 0;
        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--id") == 0 && i + 1 < argc) req.instance_id = (dmc_u32)_wtoi(argv[++i]);
            else if (_wcsicmp(argv[i], L"--mode") == 0 && i + 1 < argc) parse_mode(argv[++i], &req.mode);
        }
        if (!DeviceIoControl(h, IOCTL_DMC_SET_MODE, &req, sizeof(req), NULL, 0, &returned, NULL)) {
            fwprintf(stderr, L"Error: IOCTL_DMC_SET_MODE failed (error %lu)\n", GetLastError());
            rc = 1;
        } else {
            wprintf(L"Instance #%u switched to mode %ls\n", req.instance_id, mode_to_str(req.mode));
        }
    } else if (_wcsicmp(argv[1], L"set-policy") == 0) {
        dmc_ioctl_set_policy_req_t req = { 0, 0 };
        DWORD returned = 0;
        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--id") == 0 && i + 1 < argc) req.instance_id = (dmc_u32)_wtoi(argv[++i]);
            else if (_wcsicmp(argv[i], L"--policy") == 0 && i + 1 < argc) parse_policy(argv[++i], &req.policy);
        }
        if (!DeviceIoControl(h, IOCTL_DMC_SET_POLICY, &req, sizeof(req), NULL, 0, &returned, NULL)) {
            fwprintf(stderr, L"Error: IOCTL_DMC_SET_POLICY failed (error %lu)\n", GetLastError());
            rc = 1;
        } else {
            wprintf(L"Instance #%u switched to policy %ls\n", req.instance_id, policy_to_str(req.policy));
        }
    } else if (_wcsicmp(argv[1], L"flush") == 0) {
        dmc_ioctl_flush_req_t req = { 0, 0 };
        dmc_ioctl_flush_resp_t resp = { 0, 0 };
        DWORD returned = 0;
        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--id") == 0 && i + 1 < argc) req.instance_id = (dmc_u32)_wtoi(argv[++i]);
            else if (_wcsicmp(argv[i], L"--max-blocks") == 0 && i + 1 < argc) req.max_blocks = (dmc_u32)_wtoi(argv[++i]);
        }
        if (!DeviceIoControl(h, IOCTL_DMC_FLUSH_DIRTY, &req, sizeof(req),
                             &resp, sizeof(resp), &returned, NULL)) {
            fwprintf(stderr, L"Error: IOCTL_DMC_FLUSH_DIRTY failed (error %lu)\n", GetLastError());
            rc = 1;
        } else {
            wprintf(L"Flushed %u dirty blocks (%u remaining dirty)\n",
                    resp.blocks_flushed, resp.remaining_dirty);
        }
    } else {
        print_usage();
        rc = 1;
    }

    CloseHandle(h);
    return rc;
}
