#define DT_DRV_COMPAT microchip_maxtouch_bdm_020

#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/logging/log.h>

#include "input_maxtouch.h"

LOG_MODULE_REGISTER(maxtouch, CONFIG_INPUT_LOG_LEVEL);

#define MXT_RESET_HOLD_MS 10
#define MXT_READY_TIMEOUT_MS 200

static int mxt_seq_read(const struct device *dev, const uint16_t addr, void *buf,
                        const uint8_t len) {
    const struct mxt_config *config = dev->config;
    const uint16_t addr_lsb = sys_cpu_to_le16(addr);
    return i2c_write_read_dt(&config->bus, &addr_lsb, sizeof(addr_lsb), buf, len);
}

static int mxt_seq_write(const struct device *dev, const uint16_t addr, void *buf,
                         const uint8_t len) {
    const struct mxt_config *config = dev->config;
    struct i2c_msg msg[2];

    const uint16_t addr_lsb = sys_cpu_to_le16(addr);
    msg[0].buf = (uint8_t *)&addr_lsb;
    msg[0].len = 2U;
    msg[0].flags = I2C_MSG_WRITE;

    msg[1].buf = (uint8_t *)buf;
    msg[1].len = len;
    msg[1].flags = I2C_MSG_WRITE | I2C_MSG_STOP;

    return i2c_transfer_dt(&config->bus, msg, 2);
}

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN)
#define MXT_SCAN_SIZE 0x0800

static uint8_t mxt_scan_base[MXT_SCAN_SIZE];
static uint8_t mxt_scan_now[MXT_SCAN_SIZE];

static void mxt_mem_snapshot(const struct device *dev, uint8_t *buf) {
    struct mxt_data *data = dev->data;
    for (uint16_t a = data->mem_scan_start; a < data->mem_scan_end; a += 16) {
        mxt_seq_read(dev, a, &buf[a - data->mem_scan_start], 16);
    }
}

static void mxt_mem_scan_run(const struct device *dev) {
    struct mxt_data *data = dev->data;
    mxt_mem_snapshot(dev, mxt_scan_now);
    LOG_DBG("MEMSCAN: changed bytes (addr: old->new)");
    uint16_t changes = 0;
    for (uint16_t a = data->mem_scan_start; a < data->mem_scan_end; a++) {
        uint16_t i = a - data->mem_scan_start;
        if (mxt_scan_base[i] != mxt_scan_now[i]) {
            LOG_DBG("  %04X: %02X -> %02X", a, mxt_scan_base[i], mxt_scan_now[i]);
            if (++changes >= 64) {
                LOG_WRN("  ... truncated");
                break;
            }
        }
    }
    LOG_DBG("MEMSCAN done: %u changes", changes);
}
#endif /* CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN */

static void mxt_report_data(const struct device *dev) {
    const struct mxt_config *config = dev->config;
    struct mxt_data *data = dev->data;
    int ret;

    /* Capture the direct blocks are a live snapshot re-read on every CHG, so
     * deduplicate before reporting, the way T100 would only emit on DOWN/MOVE/UP.
     *
     * Read two memory block directly found from probes with mxt_mem_scan_run()
     * Status: bit 7 = lift-off/end of touch, low 7 bits = frame counter.
     */

    /* Multi-touch protocol:
     *   MT_SLOT(slot), ABS_X, ABS_Y, ABS_Z(1=contact / 0=lift)
     * for every slot whose contact or coordinates changed, then one sync.
     * ABS_Z gives consumers per-finger lift state; BTN_TOUCH remains the
     * aggregate transition strobe. A stationary touching finger emits no
     * frame, so its ABS_Z=1 stays latched by the consumer until it lifts.
     */
    const uint16_t block_addr[2] = {0x017E, 0x0184};
    struct mxt_touch *slots = data->touch;
    bool any_touching = false;

    for (int slot = 0; slot < 2; slot++) {
        uint8_t raw[6] = {0};
        if (mxt_seq_read(dev, block_addr[slot], raw, sizeof(raw)) != 0) {
            continue;
        }
        uint16_t x = raw[1] | (raw[2] << 8);
        uint16_t y = raw[3] | (raw[4] << 8);
        bool touching = (raw[0] & 0x80) == 0 && (raw[0] & 0x7F) != 0;
        bool changed = touching != slots[slot].touching ||
                       (touching && (x != slots[slot].x || y != slots[slot].y));
        if (changed) {
            slots[slot].x = x;
            slots[slot].y = y;
            slots[slot].touching = touching;
            slots[slot].pending = true;
        }
        any_touching |= touching;
        LOG_DBG("direct%d: s=0x%02X x/y=%d,%d touch=%d pending=%d", slot, raw[0], x, y, touching,
                slots[slot].pending);
    }

    /* Emit the key only on an aggregate touch-state transition, never on a coordinate move. */
    bool key_changed = any_touching != data->prev_any_touching;
    bool reported = false;
    uint16_t last_y = 0;

    for (int slot = 0; slot < 2; slot++) {
        if (!slots[slot].pending) {
            continue;
        }
        input_report_abs(dev, INPUT_ABS_MT_SLOT, slot, false, K_FOREVER);
        input_report_abs(dev, INPUT_ABS_X, slots[slot].x, false, K_FOREVER);
        input_report_abs(dev, INPUT_ABS_Y, slots[slot].y, false, K_FOREVER);
        input_report_abs(dev, INPUT_ABS_Z, slots[slot].touching ? 1 : 0, false, K_FOREVER);
        last_y = slots[slot].y;
        slots[slot].pending = false;
        reported = true;
    }

    if (key_changed) {
        input_report_key(dev, INPUT_BTN_TOUCH, any_touching, true, K_FOREVER);
    } else if (reported) {
        /* Flush the coordinate batch with a sync that does not touch the key. */
        input_report_abs(dev, INPUT_ABS_Y, last_y, true, K_FOREVER);
    }

    data->prev_any_touching = any_touching;

    return;
}

static void mxt_work_cb(struct k_work *work) {
    struct mxt_data *data = CONTAINER_OF(work, struct mxt_data, work);

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN)
    mxt_mem_scan_run(data->dev);
#endif
    mxt_report_data(data->dev);
}

static void mxt_gpio_cb(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    struct mxt_data *data = CONTAINER_OF(cb, struct mxt_data, gpio_cb);
    k_work_submit(&data->work);
}

static int mxt_load_object_table(const struct device *dev, struct mxt_information_block *info) {
    struct mxt_data *data = dev->data;
    int ret = 0;

    ret = mxt_seq_read(dev, MXT_REG_INFORMATION_BLOCK, info, sizeof(struct mxt_information_block));

    if (ret < 0) {
        LOG_ERR("Failed to load the info block: %d", ret);
        return ret;
    }

    // LOG_HEXDUMP_DBG(info, sizeof(struct mxt_information_block), "info block");
    LOG_DBG("Found a maXTouch: family %d, variant %d, version %d. Matrix size: "
            "%d/%d and num of objects %d",
            info->family_id, info->variant_id, info->version, info->matrix_x_size,
            info->matrix_y_size, info->num_objects);

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN)
    data->mem_scan_start = 0;
    data->mem_scan_end = 0;
#endif

    uint8_t report_id = 1;
    uint16_t object_addr =
        sizeof(struct mxt_information_block); // Object table starts after the info block
    for (int i = 0; i < info->num_objects; i++) {
        struct mxt_object_table_element obj_table;

        ret = mxt_seq_read(dev, object_addr, &obj_table, sizeof(obj_table));
        if (ret < 0) {
            LOG_ERR("Failed to load object table %d: %d", i, ret);
            return ret;
        }

        uint16_t addr = sys_le16_to_cpu(obj_table.position);

        uint8_t size = obj_table.size_minus_one + 1;
        uint8_t instances = obj_table.instances_minus_one + 1;
        uint8_t report_ids = obj_table.report_ids_per_instance * instances;
        uint16_t end = addr + size * instances;
        // /* Full object metadata. The [017E]/[0184] markers show which object
        //  * instance owns the two touch-report blocks. */
        // LOG_DBG("OBJ %2d type=%3d entry@0x%04X pos=0x%04X size=%3d inst=%3d "
        //         "span=0x%04X..0x%04X rid_first=%d rid_cnt=%d",
        //         i, obj_table.type, object_addr, addr, size, instances, addr, end, report_id,
        //         report_ids);
#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN)
        data->mem_scan_end = MAX(data->mem_scan_end, end);
#endif

        switch (obj_table.type) {
        case 7:
            data->t7_powerconfig_address = addr;
            break;
        case 8:
            data->t8_acquisitionconfig_address = addr;
            break;
        case 100:
            data->t100_multiple_touch_touchscreen_address = addr;
            data->t100_first_report_id = report_id;
            break;
        }

        object_addr += sizeof(obj_table);
        report_id += obj_table.report_ids_per_instance * (obj_table.instances_minus_one + 1);
    }

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN)
    if (data->mem_scan_end > MXT_SCAN_SIZE) {
        LOG_ERR("MEMSCAN: span end 0x%04X exceeds MXT_SCAN_SIZE 0x%04X, capping",
                data->mem_scan_end, MXT_SCAN_SIZE);
    }
    data->mem_scan_end = MIN(ROUND_UP(data->mem_scan_end, 16), MXT_SCAN_SIZE);
    LOG_DBG("MEMSCAN range: 0x%04X..0x%04X", data->mem_scan_start, data->mem_scan_end);
#endif

    return 0;
};

static int mxt_load_config(const struct device *dev,
                           const struct mxt_information_block *information) {
    struct mxt_data *data = dev->data;
    const struct mxt_config *config = dev->config;
    int ret;

    if (data->t7_powerconfig_address) {
        struct mxt_gen_powerconfig_t7 t7_conf = {0};
        ret = mxt_seq_read(dev, data->t7_powerconfig_address, &t7_conf, sizeof(t7_conf));
        if (ret < 0) {
            LOG_ERR("Failed to read T7 config: %d", ret);
            return ret;
        }
        LOG_DBG("T7 factory: idle=%d active=%d timeout=%d cfg=0x%02X", t7_conf.idleacqint,
                t7_conf.actacqint, t7_conf.actv2idleto, t7_conf.cfg);

        t7_conf.idleacqint = config->idle_acq_time;
        t7_conf.actacqint = config->active_acq_time;
        t7_conf.actv2idleto = config->active_to_idle_timeout;
        t7_conf.cfg = MXT_T7_CFG_ACTVPIPEEN |
                      MXT_T7_CFG_IDLEPIPEEN; // Enable pipelining in both active and idle mode

        ret = mxt_seq_write(dev, data->t7_powerconfig_address, &t7_conf, sizeof(t7_conf));
        if (ret < 0) {
            LOG_ERR("Failed to set T7 config: %d", ret);
            return ret;
        }
    }

    if (data->t8_acquisitionconfig_address) {
        struct mxt_gen_acquisitionconfig_t8 t8_conf = {0};
        ret = mxt_seq_read(dev, data->t8_acquisitionconfig_address, &t8_conf, sizeof(t8_conf));
        if (ret < 0) {
            LOG_ERR("Failed to read T8 config: %d", ret);
            return ret;
        }
        LOG_DBG("T8 factory: chrgtime=%d tchdrift=%d driftst=%d tchautocal=%d sync=%d "
                "acthcalst=%d acthcalsthr=%d measallow=0x%02X cfg=0x%02X",
                t8_conf.chrgtime, t8_conf.tchdrift, t8_conf.driftst, t8_conf.tchautocal,
                t8_conf.sync, t8_conf.acthcalst, t8_conf.acthcalsthr, t8_conf.measallow,
                t8_conf.cfg);

        t8_conf.chrgtime = config->charge_time;

        // Antitouch detection - reject palms etc..
        t8_conf.acthcalsthr = 50;
        t8_conf.atchfrccalthr = 50;
        t8_conf.atchfrccalratio = 25;

        ret = mxt_seq_write(dev, data->t8_acquisitionconfig_address, &t8_conf, sizeof(t8_conf));
        if (ret < 0) {
            LOG_ERR("Failed to set T8 config: %d", ret);
            return ret;
        }

        struct mxt_gen_acquisitionconfig_t8 t8_veri = {0};
        ret = mxt_seq_read(dev, data->t8_acquisitionconfig_address, &t8_veri, sizeof(t8_veri));
        LOG_DBG("T8 wrote  : chrgtime=%d acthcalsthr=%d atchfrccalthr=%d "
                "atchfrccalratio=%d measallow=0x%02X",
                t8_veri.chrgtime, t8_veri.acthcalsthr, t8_veri.atchfrccalthr,
                t8_veri.atchfrccalratio, t8_veri.measallow);
    }

    if (data->t100_multiple_touch_touchscreen_address) {
        struct mxt_touch_multiscreen_t100 t100_conf = {0};

        ret = mxt_seq_read(dev, data->t100_multiple_touch_touchscreen_address, &t100_conf,
                           sizeof(t100_conf));
        if (ret < 0) {
            LOG_ERR("Failed to load the initial T100 config: %d", ret);
            return ret;
        }

        /* My variant ships with tuned thresholds/gain and a CTRL of 0x8F
         * (SCANEN|RPTEN|ENABLE already set). Overwriting those fields with
         * generic values stops touch detection, so write back the factory
         * config unchanged. */
        LOG_DBG("T100 factory: ctrl=0x%02X numtch=%d gain=%d tchthr=%d tchhyst=%d "
                "xrange=%d yrange=%d xsize=%d ysize=%d",
                t100_conf.ctrl, t100_conf.numtch, t100_conf.gain, t100_conf.tchthr,
                t100_conf.tchhyst, t100_conf.xrange, t100_conf.yrange, t100_conf.xsize,
                t100_conf.ysize);

        t100_conf.gain = config->gain;
        t100_conf.tchthr = config->touch_threshold;
        t100_conf.tchhyst = config->touch_hysteresis;

        uint8_t cfg1 = 0;
        cfg1 |= config->swap_xy ? MXT_T100_CFG_SWITCHXY : 0;
        cfg1 |= config->invert_x ? MXT_T100_CFG_INVERTX : 0;
        cfg1 |= config->invert_y ? MXT_T100_CFG_INVERTY : 0;
        t100_conf.cfg1 = cfg1; // handle rotation, and axis inversion in hardware here

        ret = mxt_seq_write(dev, data->t100_multiple_touch_touchscreen_address, &t100_conf,
                            sizeof(t100_conf));
        if (ret < 0) {
            LOG_ERR("Failed to set T100 config: %d", ret);
            return ret;
        }

        struct mxt_touch_multiscreen_t100 t100_veri = {0};
        ret = mxt_seq_read(dev, data->t100_multiple_touch_touchscreen_address, &t100_veri,
                           sizeof(t100_veri));
        LOG_DBG("T100 wrote  : ctrl=0x%02X numtch=%d gain=%d tchthr=%d tchhyst=%d", t100_veri.ctrl,
                t100_veri.numtch, t100_veri.gain, t100_veri.tchthr, t100_veri.tchhyst);
    }

    return 0;
}

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_I2C_SCAN)
/* Fallback diagnostic: some touchpad variants answer at a different address
 * than the datasheet value. Enable the Kconfig option to log every address
 * that ACKs during init, then set the matching `reg` in the devicetree. */
static void mxt_i2c_scan(const struct device *dev) {
    const struct mxt_config *config = dev->config;
    uint8_t probe_byte = 0x00;
    struct i2c_msg msg = {
        .buf = &probe_byte,
        .len = 1,
        .flags = I2C_MSG_WRITE | I2C_MSG_STOP,
    };

    LOG_DBG("I2C scan: probing 0x08..0x7F on 0x%02X", config->bus.addr);
    for (uint16_t addr = 0x08; addr <= 0x7F; addr++) {
        if (i2c_transfer(config->bus.bus, &msg, 1, addr) == 0) {
            LOG_DBG("I2C ACK at 0x%02X", addr);
        }
    }
    LOG_DBG("I2C scan done");
}
#endif /* CONFIG_INPUT_MICROCHIP_MAXTOUCH_I2C_SCAN */

static int mxt_init(const struct device *dev) {
    struct mxt_data *data = dev->data;
    const struct mxt_config *config = dev->config;

    int ret;

    data->dev = dev;

    if (!i2c_is_ready_dt(&config->bus)) {
        LOG_ERR("i2c bus isn't ready!");
        return -EIO;
    }

    if (!device_is_ready(config->chg.port)) {
        LOG_ERR("CHG GPIO not ready");
        return -EIO;
    }

    /* CHG is an active-low open-drain output. The host must keep it an input
     * at all times and must never drive it, especially around reset when the
     * device briefly uses the line as an input itself. The pull-up to VDDIO
     * comes from the module (and optionally from the GPIO). */
    ret = gpio_pin_configure_dt(&config->chg, GPIO_INPUT);
    if (ret < 0) {
        LOG_ERR("Failed to configure CHG as input: %d", ret);
        return ret;
    }

    if (config->reset.port != NULL) {
        if (!device_is_ready(config->reset.port)) {
            LOG_ERR("RESET GPIO not ready");
            return -EIO;
        }

        /* GPIO_OUTPUT_INACTIVE on an ACTIVE_LOW spec drives the pin high. */
        ret = gpio_pin_configure_dt(&config->reset, GPIO_OUTPUT_INACTIVE);
        if (ret < 0) {
            LOG_ERR("Failed to configure RESET: %d", ret);
            return ret;
        }

        LOG_INF("mXT144U: hardware reset");
        ret = gpio_pin_set_dt(&config->reset, 1); /* logical active => physical low */
        if (ret < 0) {
            return ret;
        }
        k_msleep(MXT_RESET_HOLD_MS);

        ret = gpio_pin_set_dt(&config->reset, 0); /* release; pull-up takes it high */
        if (ret < 0) {
            return ret;
        }

        /* Wait for the device to assert CHG low. Use the *physical* level so
         * this check does not depend on GPIO_ACTIVE_LOW in the devicetree. */
        int timeout = MXT_READY_TIMEOUT_MS;
        while (gpio_pin_get_raw(config->chg.port, config->chg.pin) != 0 && timeout > 0) {
            k_msleep(1);
            timeout--;
        }
        if (timeout <= 0) {
            LOG_ERR("CHG never asserted after reset: check VDD/VDDIO and RESET wiring");
            return -ETIMEDOUT;
        }
        LOG_DBG("CHG asserted %d ms after reset release", MXT_READY_TIMEOUT_MS - timeout);
    } else {
        LOG_DBG("No RESET GPIO: relying on power-on reset (wait for CHG); CHG raw: %d",
                gpio_pin_get_raw(config->chg.port, config->chg.pin));
    }

    /* Small grace period after CHG asserts before the first I2C transfer. */
    k_msleep(5);

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_I2C_SCAN)
    mxt_i2c_scan(dev);
#endif

    struct mxt_information_block info = {0};
    ret = mxt_load_object_table(dev, &info);
    if (ret < 0) {
        LOG_ERR("Failed to load the ojbect table: %d", ret);
        return -EIO;
    }

    gpio_init_callback(&data->gpio_cb, mxt_gpio_cb, BIT(config->chg.pin));
    ret = gpio_add_callback(config->chg.port, &data->gpio_cb);
    if (ret < 0) {
        LOG_ERR("Failed to set DR callback: %d", ret);
        return -EIO;
    }

    k_work_init(&data->work, mxt_work_cb);

    ret = gpio_pin_interrupt_configure_dt(&config->chg, GPIO_INT_EDGE_TO_ACTIVE);
    if (ret < 0) {
        LOG_ERR("Failed to configure interrupt for CHG pin %d", ret);
        return -EIO;
    }

    ret = mxt_load_config(dev, &info);
    if (ret < 0) {
        LOG_ERR("Failed to load default config: %d", ret);
        return -EIO;
    }

#if defined(CONFIG_INPUT_MICROCHIP_MAXTOUCH_MEM_SCAN)
    mxt_mem_snapshot(dev, mxt_scan_base);
    LOG_DBG("MEMSCAN baseline captured");
#endif

    // Load any existing messages to clear them, ensure our edge interrupt will fire
    mxt_report_data(dev);

    return 0;
}

#define MXT_INST(n)                                                                                \
    static struct mxt_data mxt_data_##n;                                                           \
    static const struct mxt_config mxt_config_##n = {                                              \
        .bus = I2C_DT_SPEC_INST_GET(n),                                                            \
        .chg = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(n), chg_gpios, {}),                                 \
        .reset = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(n), reset_gpios, {}),                             \
        .idle_acq_time = DT_INST_PROP_OR(n, idle_acq_time_ms, 32),                                 \
        .active_acq_time = DT_INST_PROP_OR(n, active_acq_time_ms, 10),                             \
        .active_to_idle_timeout = DT_INST_PROP_OR(n, active_to_idle_timeout_ms, 50),               \
        .charge_time = DT_INST_PROP_OR(n, charge_time, 14),                                        \
        .gain = DT_INST_PROP_OR(n, gain, 20),                                                      \
        .touch_threshold = DT_INST_PROP_OR(n, touch_threshold, 30),                                \
        .touch_hysteresis = DT_INST_PROP_OR(n, touch_hysteresis, 4),                               \
        .swap_xy = DT_INST_PROP(n, swap_xy),                                                       \
        .invert_x = DT_INST_PROP(n, invert_x),                                                     \
        .invert_y = DT_INST_PROP(n, invert_y),                                                     \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, mxt_init, NULL, &mxt_data_##n, &mxt_config_##n, POST_KERNEL,          \
                          CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(MXT_INST)
