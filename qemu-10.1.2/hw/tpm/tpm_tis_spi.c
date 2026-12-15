/*
 * QEMU TCG TPM TIS SPI Device (SLB9670 compatible)
 */
#include "qemu/osdep.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "system/tpm_backend.h"
#include "tpm_prop.h"
#include "tpm_tis.h"

#define TYPE_TPM_TIS_SPI "tpm-tis-spi"
OBJECT_DECLARE_SIMPLE_TYPE(TPMTISSpiState, TPM_TIS_SPI)

typedef enum {
    SPI_TPM_STATE_IDLE = 0,
    SPI_TPM_STATE_ADDR1,
    SPI_TPM_STATE_ADDR2,
    SPI_TPM_STATE_ADDR3,
    SPI_TPM_STATE_DATA,
} SpiTpmState;

struct TPMTISSpiState {
    SSIPeripheral parent_obj;
    TPMState state;
    SpiTpmState spi_state;
    bool is_read;
    uint8_t xfer_len;
    uint8_t xfer_idx;
    uint32_t addr;
    uint8_t data_buf[64];
};

static int tpm_tis_spi_cs(SSIPeripheral *ss, bool select)
{
    TPMTISSpiState *s = TPM_TIS_SPI(ss);
    s->spi_state = SPI_TPM_STATE_IDLE;
    s->xfer_idx = 0;
    return 0;
}

static uint32_t tpm_tis_spi_transfer(SSIPeripheral *ss, uint32_t tx)
{
    TPMTISSpiState *s = TPM_TIS_SPI(ss);
    uint8_t byte = tx & 0xff;
    uint32_t rx = 0xff;

    switch (s->spi_state) {
    case SPI_TPM_STATE_IDLE:
        s->is_read = (byte & 0x80) != 0;
        s->xfer_len = (byte & 0x3f) + 1;
        s->xfer_idx = 0;
        s->addr = 0;
        s->spi_state = SPI_TPM_STATE_ADDR1;
        rx = 0x00;
        break;
    case SPI_TPM_STATE_ADDR1:
        s->addr = ((uint32_t)byte) << 16;
        s->spi_state = SPI_TPM_STATE_ADDR2;
        rx = 0x00;
        break;
    case SPI_TPM_STATE_ADDR2:
        s->addr |= ((uint32_t)byte) << 8;
        s->spi_state = SPI_TPM_STATE_ADDR3;
        rx = 0x00;
        break;
    case SPI_TPM_STATE_ADDR3:
        s->addr |= (uint32_t)byte;
        s->spi_state = SPI_TPM_STATE_DATA;
        if (s->is_read) {
            uint32_t reg_addr = s->addr & 0xffff;
            if (s->xfer_len == 4 && (reg_addr & 3) == 0 && (reg_addr & 0x0fff) != 0x0024) {
                uint32_t val32 = tpm_tis_read_data(&s->state, reg_addr, 4);
                s->data_buf[0] = val32 & 0xff;
                s->data_buf[1] = (val32 >> 8) & 0xff;
                s->data_buf[2] = (val32 >> 16) & 0xff;
                s->data_buf[3] = (val32 >> 24) & 0xff;
            } else if (s->xfer_len == 2 && (reg_addr & 1) == 0 && (reg_addr & 0x0fff) != 0x0024) {
                uint32_t val16 = tpm_tis_read_data(&s->state, reg_addr, 2);
                s->data_buf[0] = val16 & 0xff;
                s->data_buf[1] = (val16 >> 8) & 0xff;
            } else {
                for (uint8_t i = 0; i < s->xfer_len && i < sizeof(s->data_buf); i++) {
                    uint32_t a = ((reg_addr & 0x0fff) >= 0x0024 && (reg_addr & 0x0fff) <= 0x0027)
                                 ? reg_addr : (reg_addr + i);
                    s->data_buf[i] = tpm_tis_read_data(&s->state, a, 1) & 0xff;
                }
            }
        }
        rx = 0x01;
        break;
    case SPI_TPM_STATE_DATA:
        if (s->xfer_idx < s->xfer_len && s->xfer_idx < sizeof(s->data_buf)) {
            if (s->is_read) {
                rx = s->data_buf[s->xfer_idx];
            } else {
                s->data_buf[s->xfer_idx] = byte;
                rx = 0xff;
                if (s->xfer_idx + 1 == s->xfer_len) {
                    uint32_t reg_addr = s->addr & 0xffff;
                    if (s->xfer_len == 4 && (reg_addr & 3) == 0 && (reg_addr & 0x0fff) != 0x0024) {
                        uint32_t val32 = (uint32_t)s->data_buf[0] |
                                         ((uint32_t)s->data_buf[1] << 8) |
                                         ((uint32_t)s->data_buf[2] << 16) |
                                         ((uint32_t)s->data_buf[3] << 24);
                        tpm_tis_write_data(&s->state, reg_addr, val32, 4);
                    } else if (s->xfer_len == 2 && (reg_addr & 1) == 0 && (reg_addr & 0x0fff) != 0x0024) {
                        uint32_t val16 = (uint32_t)s->data_buf[0] |
                                         ((uint32_t)s->data_buf[1] << 8);
                        tpm_tis_write_data(&s->state, reg_addr, val16, 2);
                    } else {
                        for (uint8_t i = 0; i < s->xfer_len; i++) {
                            uint32_t a = ((reg_addr & 0x0fff) >= 0x0024 && (reg_addr & 0x0fff) <= 0x0027)
                                         ? reg_addr : (reg_addr + i);
                            tpm_tis_write_data(&s->state, a, s->data_buf[i], 1);
                        }
                    }
                }
            }
            s->xfer_idx++;
        }
        break;
    }
    return rx;
}

static void tpm_tis_spi_request_completed(TPMIf *ti, int ret)
{
    TPMTISSpiState *s = TPM_TIS_SPI(ti);
    tpm_tis_request_completed(&s->state, ret);
}

static enum TPMVersion tpm_tis_spi_get_version(TPMIf *ti)
{
    TPMTISSpiState *s = TPM_TIS_SPI(ti);
    return tpm_backend_get_tpm_version(s->state.be_driver);
}

static void tpm_tis_spi_reset(DeviceState *dev)
{
    TPMTISSpiState *s = TPM_TIS_SPI(dev);
    s->spi_state = SPI_TPM_STATE_IDLE;
    s->xfer_idx = 0;
    tpm_tis_reset(&s->state);
}

static void tpm_tis_spi_realize(SSIPeripheral *ss, Error **errp)
{
    TPMTISSpiState *s = TPM_TIS_SPI(ss);

    if (!tpm_find()) {
        error_setg(errp, "at most one TPM device is permitted");
        return;
    }
    if (!s->state.be_driver) {
        error_setg(errp, "'tpmdev' property is required");
        return;
    }
    qdev_init_gpio_out(DEVICE(ss), &s->state.irq, 1);
}

static const Property tpm_tis_spi_properties[] = {
    DEFINE_PROP_TPMBE("tpmdev", TPMTISSpiState, state.be_driver),
    DEFINE_PROP_UINT32("irq", TPMTISSpiState, state.irq_num, 0),
};

static const VMStateDescription vmstate_tpm_tis_spi = {
    .name = "tpm-tis-spi",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(is_read, TPMTISSpiState),
        VMSTATE_UINT8(xfer_len, TPMTISSpiState),
        VMSTATE_UINT8(xfer_idx, TPMTISSpiState),
        VMSTATE_UINT32(addr, TPMTISSpiState),
        VMSTATE_END_OF_LIST()
    }
};

static void tpm_tis_spi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);
    TPMIfClass *tc = TPM_IF_CLASS(klass);

    k->realize = tpm_tis_spi_realize;
    k->transfer = tpm_tis_spi_transfer;
    k->set_cs = tpm_tis_spi_cs;
    k->cs_polarity = SSI_CS_LOW;

    device_class_set_props(dc, tpm_tis_spi_properties);
    dc->vmsd = &vmstate_tpm_tis_spi;
    device_class_set_legacy_reset(dc, tpm_tis_spi_reset);

    tc->model = TPM_MODEL_TPM_TIS;
    tc->request_completed = tpm_tis_spi_request_completed;
    tc->get_version = tpm_tis_spi_get_version;
}

static const TypeInfo tpm_tis_spi_info = {
    .name          = TYPE_TPM_TIS_SPI,
    .parent        = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(TPMTISSpiState),
    .class_init    = tpm_tis_spi_class_init,
    .interfaces    = (const InterfaceInfo[]) {
        { TYPE_TPM_IF },
        { }
    }
};

static void tpm_tis_spi_register_types(void)
{
    type_register_static(&tpm_tis_spi_info);
}

type_init(tpm_tis_spi_register_types)
