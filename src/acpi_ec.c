#include <acpi/acpi.h>

#include "kernel/diagnostics/klog.h"
#include "drivers/interrupts/timer.h"
#include "kernel/sync/spinlock.h"
#include "kernel/process/scheduler.h"

#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

void *acpi_map_phys(unsigned long long phys);

#define EC_STS_OBF (1u << 0)
#define EC_STS_IBF (1u << 1)
#define EC_STS_SCI_EVT (1u << 5)

#define EC_CMD_READ 0x80
#define EC_CMD_WRITE 0x81
#define EC_CMD_QUERY 0x84

static uint16_t g_ec_cmd = 0x66;
static uint16_t g_ec_data = 0x62;
static bool g_ec_ports_known = false;
static bool g_ec_installed = false;
static uacpi_namespace_node *g_ec_node = NULL;
static spinlock_t g_ec_lock = SPINLOCK_INIT;
static uint32_t g_ec_timeouts = 0;

static inline uint8_t ec_inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void ec_outb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0,%1" ::"a"(v), "Nd"(port));
}

static bool ec_wait_ibf_clear(uint32_t timeout_ms) {
    uint64_t start = timer_ticks();
    while (ec_inb(g_ec_cmd) & EC_STS_IBF) {
        if (timer_ticks() - start >= timeout_ms)
            return false;
        __asm__ volatile("pause");
    }
    return true;
}

static bool ec_wait_obf_set(uint32_t timeout_ms) {
    uint64_t start = timer_ticks();
    while (!(ec_inb(g_ec_cmd) & EC_STS_OBF)) {
        if (timer_ticks() - start >= timeout_ms)
            return false;
        __asm__ volatile("pause");
    }
    return true;
}

static bool ec_read_locked(uint8_t offset, uint8_t *out) {
    if (!ec_wait_ibf_clear(100))
        return false;
    ec_outb(g_ec_cmd, EC_CMD_READ);
    if (!ec_wait_ibf_clear(100))
        return false;
    ec_outb(g_ec_data, offset);
    if (!ec_wait_obf_set(100))
        return false;
    *out = ec_inb(g_ec_data);
    return true;
}

static bool ec_write_locked(uint8_t offset, uint8_t value) {
    if (!ec_wait_ibf_clear(100))
        return false;
    ec_outb(g_ec_cmd, EC_CMD_WRITE);
    if (!ec_wait_ibf_clear(100))
        return false;
    ec_outb(g_ec_data, offset);
    if (!ec_wait_ibf_clear(100))
        return false;
    ec_outb(g_ec_data, value);
    if (!ec_wait_ibf_clear(100))
        return false;
    return true;
}

static void ec_note_timeout(const char *what, uint8_t offset) {
    g_ec_timeouts++;
    if (g_ec_timeouts <= 8)
        klogf(KLOG_WARN, "acpi: EC %s timeout off=0x%x sts=0x%x", what,
              offset, ec_inb(g_ec_cmd));
}

bool acpi_ec_read(uint8_t offset, uint8_t *out) {
    if (!out)
        return false;
    spin_lock(&g_ec_lock);
    if (ec_inb(g_ec_cmd) & EC_STS_OBF)
        (void)ec_inb(g_ec_data);
    bool ok = ec_read_locked(offset, out);
    spin_unlock(&g_ec_lock);
    if (!ok)
        ec_note_timeout("read", offset);
    return ok;
}

bool acpi_ec_write(uint8_t offset, uint8_t value) {
    spin_lock(&g_ec_lock);
    bool ok = ec_write_locked(offset, value);
    spin_unlock(&g_ec_lock);
    if (!ok)
        ec_note_timeout("write", offset);
    return ok;
}

static bool ec_query(uint8_t *out) {
    spin_lock(&g_ec_lock);
    bool ok = false;
    if (ec_inb(g_ec_cmd) & EC_STS_SCI_EVT) {
        if (ec_wait_ibf_clear(100)) {
            ec_outb(g_ec_cmd, EC_CMD_QUERY);
            if (ec_wait_obf_set(100)) {
                *out = ec_inb(g_ec_data);
                ok = true;
            }
        }
    }
    spin_unlock(&g_ec_lock);
    return ok;
}

static volatile int g_ec_events_busy;
static uint32_t g_ec_event_logs;

void acpi_ec_poll_events(void) {
    if (!g_ec_installed || !g_ec_node || !scheduler_is_running())
        return;
    if (__atomic_exchange_n(&g_ec_events_busy, 1, __ATOMIC_ACQUIRE))
        return;
    for (int i = 0; i < 16; i++) {
        uint8_t q = 0;
        if (!ec_query(&q) || q == 0)
            break;
        static const char hex[] = "0123456789ABCDEF";
        char name[5] = {'_', 'Q', hex[q >> 4], hex[q & 0xF], 0};
        bool log = g_ec_event_logs < 64;
        if (log) {
            g_ec_event_logs++;
            klogf(KLOG_INFO, "acpi: EC event %s run", name);
        }
        uint64_t start = timer_ticks();
        uacpi_status st = uacpi_eval(g_ec_node, name, NULL, NULL);
        uint64_t took = timer_ticks() - start;
        if (log || took > 500)
            klogf(KLOG_INFO, "acpi: EC event %s done %s in %llu ms", name,
                  uacpi_status_to_string(st), (unsigned long long)took);
    }
    __atomic_store_n(&g_ec_events_busy, 0, __ATOMIC_RELEASE);
}

static int32_t g_ec_thread = -1;

static void ec_event_thread(void *arg) {
    (void)arg;
    klog(KLOG_INFO, "acpi: EC event thread started");
    for (;;) {
        scheduler_sleep(250);
        acpi_ec_poll_events();
    }
}

void acpi_ec_start_event_thread(void) {
    if (g_ec_thread >= 0 || !g_ec_installed)
        return;
    g_ec_thread = scheduler_create_thread(ec_event_thread, NULL, "acpi-ec", 1, -1);
    if (g_ec_thread < 0)
        klog(KLOG_WARN, "acpi: cannot create EC event thread");
}

static char g_ecdt_path[64];

static void ec_parse_ecdt(void) {
    void *ptr = acpi_find_table("ECDT");
    if (!ptr)
        return;
    const uint8_t *t = (const uint8_t *)ptr;
    uint32_t len = (uint32_t)t[4] | ((uint32_t)t[5] << 8) |
                   ((uint32_t)t[6] << 16) | ((uint32_t)t[7] << 24);
    if (len < 60)
        return;
    uint8_t ctl_space = t[36];
    uint64_t ctl_addr = 0;
    for (int i = 7; i >= 0; i--)
        ctl_addr = (ctl_addr << 8) | t[36 + 4 + i];
    uint8_t data_space = t[48];
    uint64_t data_addr = 0;
    for (int i = 7; i >= 0; i--)
        data_addr = (data_addr << 8) | t[48 + 4 + i];
    if (ctl_space == 1 && data_space == 1 && ctl_addr <= 0xFFFF &&
        data_addr <= 0xFFFF && ctl_addr != 0 && data_addr != 0) {
        g_ec_cmd = (uint16_t)ctl_addr;
        g_ec_data = (uint16_t)data_addr;
        g_ec_ports_known = true;
        klogf(KLOG_INFO, "acpi: ECDT ec cmd=0x%x data=0x%x", g_ec_cmd,
              g_ec_data);
    }
    if (len > 65) {
        uint32_t n = 0;
        for (uint32_t i = 65; i < len && n + 1 < sizeof(g_ecdt_path); i++) {
            char ch = (char)t[i];
            if (!ch)
                break;
            g_ecdt_path[n++] = ch;
        }
        g_ecdt_path[n] = 0;
    }
}

static uacpi_status ec_region_handler(uacpi_region_op op,
                                      uacpi_handle op_data) {
    if (op != UACPI_REGION_OP_READ && op != UACPI_REGION_OP_WRITE)
        return UACPI_STATUS_OK;
    uacpi_region_rw_data *rw = (uacpi_region_rw_data *)op_data;
    if (!rw || rw->byte_width == 0 || rw->byte_width > 4)
        return UACPI_STATUS_INVALID_ARGUMENT;
    if (rw->offset > 0xFF)
        return UACPI_STATUS_INVALID_ARGUMENT;
    if (op == UACPI_REGION_OP_READ) {
        uint64_t val = 0;
        for (uint8_t i = 0; i < rw->byte_width; i++) {
            uint8_t b = 0;
            if (!acpi_ec_read((uint8_t)(rw->offset + i), &b))
                return UACPI_STATUS_HARDWARE_TIMEOUT;
            val |= (uint64_t)b << (i * 8);
        }
        rw->value = val;
        return UACPI_STATUS_OK;
    }
    for (uint8_t i = 0; i < rw->byte_width; i++) {
        uint8_t b = (uint8_t)((rw->value >> (i * 8)) & 0xFF);
        if (!acpi_ec_write((uint8_t)(rw->offset + i), b))
            return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    return UACPI_STATUS_OK;
}

struct ec_crs_ctx {
    uint16_t ports[2];
    uint32_t count;
};

static uacpi_iteration_decision ec_crs_cb(void *user, uacpi_resource *res) {
    struct ec_crs_ctx *c = (struct ec_crs_ctx *)user;
    uint16_t port = 0;
    if (res->type == UACPI_RESOURCE_TYPE_IO)
        port = res->io.minimum;
    else if (res->type == UACPI_RESOURCE_TYPE_FIXED_IO)
        port = res->fixed_io.address;
    else
        return UACPI_ITERATION_DECISION_CONTINUE;
    if (c->count < 2)
        c->ports[c->count++] = port;
    return c->count < 2 ? UACPI_ITERATION_DECISION_CONTINUE
                        : UACPI_ITERATION_DECISION_BREAK;
}

static void ec_parse_crs(uacpi_namespace_node *node) {
    struct ec_crs_ctx c = {{0, 0}, 0};
    uacpi_status st =
        uacpi_for_each_device_resource(node, "_CRS", ec_crs_cb, &c);
    if (st != UACPI_STATUS_OK || c.count < 2 || !c.ports[0] || !c.ports[1]) {
        klogf(KLOG_DEBUG, "acpi: EC _CRS unusable (%s, %u ports)",
              uacpi_status_to_string(st), c.count);
        return;
    }
    if (g_ec_ports_known &&
        (g_ec_data != c.ports[0] || g_ec_cmd != c.ports[1]))
        klogf(KLOG_WARN, "acpi: EC _CRS data=0x%x cmd=0x%x differs from ECDT",
              c.ports[0], c.ports[1]);
    g_ec_data = c.ports[0];
    g_ec_cmd = c.ports[1];
    g_ec_ports_known = true;
}

struct ec_find_ctx {
    uacpi_namespace_node *node;
};

static uacpi_iteration_decision ec_find_cb(void *ctx,
                                           uacpi_namespace_node *node,
                                           uacpi_u32 depth) {
    (void)depth;
    struct ec_find_ctx *c = (struct ec_find_ctx *)ctx;
    uacpi_id_string *hid = NULL;
    if (uacpi_eval_hid(node, &hid) != UACPI_STATUS_OK)
        return UACPI_ITERATION_DECISION_CONTINUE;
    bool match = hid->value && hid->value[0] == 'P' &&
                 __builtin_strcmp(hid->value, "PNP0C09") == 0;
    uacpi_free_id_string(hid);
    if (match) {
        uacpi_u32 sta = 0x0F;
        if (uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK && !(sta & 0x01)) {
            const char *path = uacpi_namespace_node_generate_absolute_path(node);
            klogf(KLOG_INFO, "acpi: EC %s skipped (_STA=0x%x)", path ? path : "?", sta);
            if (path)
                uacpi_free_absolute_path(path);
            return UACPI_ITERATION_DECISION_CONTINUE;
        }
        c->node = node;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void acpi_ec_install_early(void) {
    if (g_ec_installed)
        return;
    ec_parse_ecdt();
    struct ec_find_ctx ctx = {0};
    uacpi_status st = UACPI_STATUS_OK;
    if (g_ecdt_path[0]) {
        uacpi_namespace_node *node = NULL;
        if (uacpi_namespace_node_find(NULL, g_ecdt_path, &node) == UACPI_STATUS_OK && node)
            ctx.node = node;
        klogf(KLOG_INFO, "acpi: ECDT EC path %s %s", g_ecdt_path,
              ctx.node ? "found" : "not in namespace");
    }
    if (!ctx.node)
        st = uacpi_namespace_for_each_child(
            uacpi_namespace_root(), ec_find_cb, NULL, UACPI_OBJECT_DEVICE_BIT,
            UACPI_MAX_DEPTH_ANY, &ctx);
    if (st != UACPI_STATUS_OK || !ctx.node) {
        klog(KLOG_DEBUG, "acpi: no PNP0C09 EC device, EC handler skipped");
        return;
    }
    {
        const char *path = uacpi_namespace_node_generate_absolute_path(ctx.node);
        klogf(KLOG_INFO, "acpi: EC device %s", path ? path : "?");
        if (path)
            uacpi_free_absolute_path(path);
    }
    ec_parse_crs(ctx.node);
    uint8_t sts = ec_inb(g_ec_cmd);
    if (sts == 0xFF) {
        klogf(KLOG_WARN, "acpi: EC status port 0x%x reads 0xFF, skipped",
              g_ec_cmd);
        return;
    }
    st = uacpi_install_address_space_handler(
        ctx.node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER,
        ec_region_handler, NULL);
    if (st != UACPI_STATUS_OK) {
        klogf(KLOG_WARN, "acpi: EC handler install failed: %s",
              uacpi_status_to_string(st));
        return;
    }
    g_ec_node = ctx.node;
    g_ec_installed = true;
    klogf(KLOG_OK, "acpi: EC handler ready (cmd=0x%x data=0x%x sts=0x%x)",
          g_ec_cmd, g_ec_data, sts);
}

void acpi_ec_init(void) {
    if (!acpi_uacpi_full_ready())
        return;
    if (!g_ec_installed)
        acpi_ec_install_early();
}

bool acpi_ec_ready(void) {
    return g_ec_installed;
}
