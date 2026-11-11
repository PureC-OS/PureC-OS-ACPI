#include <acpi/acpi.h>

#include "kernel/diagnostics/klog.h"
#include "lib/string.h"
#include "drivers/interrupts/timer.h"

#include <uacpi/namespace.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

static bool pkg_u64(uacpi_object_array *arr, uint32_t idx, uint64_t *out) {
    if (!arr || idx >= arr->count || !out)
        return false;
    uacpi_object *o = arr->objects[idx];
    if (!o || !uacpi_object_is(o, UACPI_OBJECT_INTEGER))
        return false;
    return uacpi_object_get_integer(o, out) == UACPI_STATUS_OK;
}

static bool pkg_str(uacpi_object_array *arr, uint32_t idx, char *dst,
                    uint32_t cap) {
    if (!arr || idx >= arr->count || !dst || cap == 0)
        return false;
    uacpi_object *o = arr->objects[idx];
    if (!o || !uacpi_object_is(o, UACPI_OBJECT_STRING))
        return false;
    uacpi_data_view v;
    if (uacpi_object_get_string(o, &v) != UACPI_STATUS_OK)
        return false;
    if (!v.text || v.length == 0)
        return false;
    uint32_t n = (uint32_t)v.length;
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, v.text, n);
    dst[n] = '\0';
    return true;
}

struct bat_find_ctx {
    uacpi_namespace_node *hid_match;
    uacpi_namespace_node *any_bif;
};

static uacpi_iteration_decision bat_find_cb(void *ctx,
                                            uacpi_namespace_node *node,
                                            uacpi_u32 depth) {
    (void)depth;
    struct bat_find_ctx *c = (struct bat_find_ctx *)ctx;
    uacpi_id_string *hid = NULL;
    if (uacpi_eval_hid(node, &hid) == UACPI_STATUS_OK) {
        if (hid->value &&
            __builtin_strcmp(hid->value, "PNP0C0A") == 0) {
            uacpi_free_id_string(hid);
            uacpi_u32 sta = 0x1F;
            bool sta_ok = uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK;
            const char *path = uacpi_namespace_node_generate_absolute_path(node);
            klogf(KLOG_INFO, "acpi: battery candidate %s _STA=%s0x%x",
                  path ? path : "?", sta_ok ? "" : "(none) ", sta);
            if (path)
                uacpi_free_absolute_path(path);
            if (!(sta & 0x01))
                return UACPI_ITERATION_DECISION_CONTINUE;
            if (!c->hid_match)
                c->hid_match = node;
            if (sta & 0x10) {
                c->hid_match = node;
                return UACPI_ITERATION_DECISION_BREAK;
            }
            return UACPI_ITERATION_DECISION_CONTINUE;
        }
        uacpi_free_id_string(hid);
    }
    if (!c->any_bif) {
        uacpi_object *pkg = NULL;
        if (uacpi_eval_simple_package(node, "_BIF", &pkg) ==
                UACPI_STATUS_OK ||
            uacpi_eval_simple_package(node, "_BIX", &pkg) ==
                UACPI_STATUS_OK) {
            uacpi_object_unref(pkg);
            c->any_bif = node;
        }
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_namespace_node *g_bat_node = NULL;

static uacpi_namespace_node *battery_find_node(void) {
    if (g_bat_node)
        return g_bat_node;
    struct bat_find_ctx ctx = {0};
    uacpi_status st = uacpi_namespace_for_each_child(
        uacpi_namespace_root(), bat_find_cb, NULL, UACPI_OBJECT_DEVICE_BIT,
        UACPI_MAX_DEPTH_ANY, &ctx);
    if (st != UACPI_STATUS_OK)
        return NULL;
    g_bat_node = ctx.hid_match ? ctx.hid_match : ctx.any_bif;
    if (g_bat_node) {
        const char *path = uacpi_namespace_node_generate_absolute_path(g_bat_node);
        klogf(KLOG_INFO, "acpi: battery node %s", path ? path : "?");
        if (path)
            uacpi_free_absolute_path(path);
    }
    return g_bat_node;
}

bool acpi_battery_present_in_namespace(void) {
    if (!acpi_uacpi_full_ready())
        return false;
    return battery_find_node() != NULL;
}

#define BAT_UNKNOWN 0xFFFFFFFFull

static bool bat_known(uint64_t v) {
    return v != BAT_UNKNOWN && v != 0xFFFFFFFFFFFFFFFFull;
}

static bool bat_read_info(uacpi_namespace_node *bat, uint64_t *unit,
                          uint64_t *design, uint64_t *full,
                          uint64_t *voltage, char *model, uint32_t mcap) {
    uacpi_object *pkg = NULL;
    bool ok = false;
    if (uacpi_eval_simple_package(bat, "_BIX", &pkg) == UACPI_STATUS_OK) {
        uacpi_object_array arr;
        if (uacpi_object_get_package(pkg, &arr) == UACPI_STATUS_OK &&
            arr.count >= 17) {
            ok = pkg_u64(&arr, 1, unit) && pkg_u64(&arr, 2, design) &&
                 pkg_u64(&arr, 3, full) && pkg_u64(&arr, 5, voltage);
            pkg_str(&arr, 16, model, mcap);
        }
        uacpi_object_unref(pkg);
        pkg = NULL;
    }
    if (ok)
        return true;
    if (uacpi_eval_simple_package(bat, "_BIF", &pkg) == UACPI_STATUS_OK) {
        uacpi_object_array arr;
        if (uacpi_object_get_package(pkg, &arr) == UACPI_STATUS_OK &&
            arr.count >= 13) {
            ok = pkg_u64(&arr, 0, unit) && pkg_u64(&arr, 1, design) &&
                 pkg_u64(&arr, 2, full) && pkg_u64(&arr, 4, voltage);
            pkg_str(&arr, 9, model, mcap);
        }
        uacpi_object_unref(pkg);
    }
    return ok;
}

static struct acpi_battery_live g_bat_cache;
static uint64_t g_bat_cache_ms = 0;
static bool g_bat_cache_ok = false;
static uint32_t g_bat_logged_pct = 0xFFFFFFFFu;
static uint32_t g_bat_logged_chg = 0xFFFFFFFFu;
static uint32_t g_bat_fail_logs = 0;

static bool bat_fail(const char *why) {
    if (g_bat_fail_logs < 6) {
        g_bat_fail_logs++;
        klogf(KLOG_WARN, "acpi: battery read failed: %s", why);
    }
    return false;
}

static bool battery_refresh_now(struct acpi_battery_live *out) {
    uacpi_namespace_node *bat = battery_find_node();
    if (!bat)
        return bat_fail("no battery node");

    acpi_ec_poll_events();

    out->present = true;
    uint64_t sta = 0;
    uacpi_status sta_st = uacpi_eval_simple_integer(bat, "_STA", &sta);
    static uint64_t logged_sta = 0xFFFFFFFFFFFFFFFFull;
    if (sta_st == UACPI_STATUS_OK && sta != logged_sta) {
        logged_sta = sta;
        klogf(KLOG_INFO, "acpi: battery _STA=0x%llx", (unsigned long long)sta);
    } else if (sta_st != UACPI_STATUS_OK && g_bat_fail_logs < 6) {
        g_bat_fail_logs++;
        klogf(KLOG_WARN, "acpi: battery _STA failed: %s",
              uacpi_status_to_string(sta_st));
    }
    if (sta_st == UACPI_STATUS_OK && (sta & 0x10) == 0) {
        out->present = false;
        out->valid = true;
        return true;
    }

    uint64_t unit = 0, design = 0, full = 0, voltage = 0;
    if (!bat_read_info(bat, &unit, &design, &full, &voltage, out->model,
                       sizeof(out->model)))
        return bat_fail("_BIX/_BIF");
    if (!bat_known(full) || full == 0)
        full = design;
    if (!bat_known(full) || full == 0)
        return bat_fail("capacity unknown");

    uacpi_object *pkg = NULL;
    if (uacpi_eval_simple_package(bat, "_BST", &pkg) != UACPI_STATUS_OK)
        return bat_fail("_BST eval");
    uint64_t state = 0, rate = 0, remaining = 0, present_volt = 0;
    bool ok = false;
    uacpi_object_array bst;
    if (uacpi_object_get_package(pkg, &bst) == UACPI_STATUS_OK &&
        bst.count >= 4) {
        ok = pkg_u64(&bst, 0, &state) && pkg_u64(&bst, 1, &rate) &&
             pkg_u64(&bst, 2, &remaining) && pkg_u64(&bst, 3, &present_volt);
    }
    uacpi_object_unref(pkg);
    if (!ok)
        return bat_fail("_BST package");
    if (!bat_known(remaining))
        return bat_fail("remaining unknown");
    if (!bat_known(rate))
        rate = 0;
    if (!bat_known(present_volt))
        present_volt = bat_known(voltage) ? voltage : 0;
    if (rate & 0x80000000ull)
        rate = (0x100000000ull - (rate & 0xFFFFFFFFull));

    uint64_t pct = (remaining * 100 + full / 2) / full;
    if (pct > 100)
        pct = 100;
    out->percent = (uint32_t)pct;
    out->charging = (state & 0x02) ? 1 : 0;
    out->voltage_mv = (uint32_t)present_volt;
    if (unit == 1)
        out->current_ma = (uint32_t)rate;
    else if (present_volt > 0)
        out->current_ma = (uint32_t)((rate * 1000) / present_volt);
    else
        out->current_ma = 0;
    out->remaining_min = 0;
    if (rate > 0) {
        if (out->charging) {
            if (full > remaining)
                out->remaining_min = (uint32_t)(((full - remaining) * 60) / rate);
        } else if (state & 0x01) {
            out->remaining_min = (uint32_t)((remaining * 60) / rate);
        }
    }
    out->valid = true;
    if (out->percent != g_bat_logged_pct || out->charging != g_bat_logged_chg) {
        g_bat_logged_pct = out->percent;
        g_bat_logged_chg = out->charging;
        klogf(KLOG_INFO,
              "acpi: battery %u%% %s state=0x%llx rem=%llu full=%llu rate=%llu unit=%s %umV%s%s",
              out->percent, out->charging ? "charging" : "discharging",
              (unsigned long long)state, (unsigned long long)remaining,
              (unsigned long long)full, (unsigned long long)rate,
              unit == 1 ? "mAh" : "mWh", out->voltage_mv,
              out->model[0] ? " " : "", out->model);
    }
    return true;
}

bool acpi_battery_refresh(struct acpi_battery_live *out) {
    if (out)
        memset(out, 0, sizeof(*out));
    if (!out || !acpi_uacpi_full_ready())
        return false;
    uint64_t now = timer_ticks();
    if (g_bat_cache_ms && now - g_bat_cache_ms < 2000) {
        *out = g_bat_cache;
        return g_bat_cache_ok;
    }
    struct acpi_battery_live fresh;
    memset(&fresh, 0, sizeof(fresh));
    bool ok = battery_refresh_now(&fresh);
    g_bat_cache = fresh;
    g_bat_cache_ok = ok;
    g_bat_cache_ms = now ? now : 1;
    *out = fresh;
    return ok;
}
