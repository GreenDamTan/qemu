/*
 * eMMC partition isolation and RPMB access regressions.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci.h"

#define BOOT_SIZE (4 * 1024 * 1024)
#define RPMB_SIZE (2 * 1024 * 1024)
#define USER_OFFSET (2 * BOOT_SIZE + RPMB_SIZE)
#define USER_SIZE (64 * 1024 * 1024)
#define FRAME_SIZE 512
#define FRAME_MAC 196
#define FRAME_DATA 228
#define FRAME_COUNTER 500
#define FRAME_ADDRESS 504
#define FRAME_COUNT 506
#define FRAME_RESULT 508
#define FRAME_REQUEST 510
#define RPMB_BLOCKS (RPMB_SIZE / 256)
#define ADDRESS_ERROR (1U << 30)
#define OUT_OF_RANGE (1U << 31)

typedef struct EMMCTest {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    char *path;
    int fd;
    bool high_capacity;
} EMMCTest;

static uint32_t emmc_command(EMMCTest *s, unsigned cmd, uint32_t arg,
                             bool data, unsigned count, bool read)
{
    qpci_io_writew(s->dev, s->bar, 0x30, 0xffff);
    qpci_io_writew(s->dev, s->bar, 0x32, 0xffff);
    qpci_io_writew(s->dev, s->bar, 0x04, FRAME_SIZE);
    qpci_io_writew(s->dev, s->bar, 0x06, count);
    qpci_io_writel(s->dev, s->bar, 0x08, arg);
    qpci_io_writew(s->dev, s->bar, 0x0c,
                   0x02 | (count > 1 ? 0x20 : 0) | (read ? 0x10 : 0));
    qpci_io_writew(s->dev, s->bar, 0x0e,
                   (cmd << 8) | (data ? 0x20 : 0) | (cmd ? 2 : 0));
    return qpci_io_readl(s->dev, s->bar, 0x10);
}

static void emmc_fifo(EMMCTest *s, uint8_t *frame, bool read)
{
    for (unsigned i = 0; i < FRAME_SIZE; i += 4) {
        if (read) {
            stl_le_p(frame + i, qpci_io_readl(s->dev, s->bar, 0x20));
        } else {
            qpci_io_writel(s->dev, s->bar, 0x20, ldl_le_p(frame + i));
        }
    }
    qtest_clock_step(s->qts, 1000000);
}

static void emmc_select(EMMCTest *s, unsigned partition)
{
    uint32_t status = emmc_command(s, 6, 0x03b30000 | (partition << 8),
                                    false, 0, false);

    g_assert_cmphex(status & (ADDRESS_ERROR | OUT_OF_RANGE), ==, 0);
    qtest_clock_step(s->qts, 1000000);
}

static void rpmb_send(EMMCTest *s, uint8_t *frame)
{
    emmc_command(s, 23, 1, false, 0, false);
    emmc_command(s, 25, 0, true, 1, false);
    emmc_fifo(s, frame, false);
}

static void rpmb_read(EMMCTest *s, uint8_t *frame, unsigned count)
{
    emmc_command(s, 23, count, false, 0, false);
    emmc_command(s, 18, 0, true, count, true);
    for (unsigned i = 0; i < count; i++) {
        emmc_fifo(s, frame + i * FRAME_SIZE, true);
    }
}

static void rpmb_request(uint8_t *frame, unsigned request, unsigned address)
{
    memset(frame, 0, FRAME_SIZE);
    stw_be_p(frame + FRAME_ADDRESS, address);
    stw_be_p(frame + FRAME_REQUEST, request);
}

static void emmc_init_with_cid(EMMCTest *s, const char *cid)
{
    g_autofree char *cid_option = cid ? g_strdup_printf(",cid=%s", cid) :
                                     g_strdup("");
    uint8_t sentinel[FRAME_SIZE];
    uint8_t frame[FRAME_SIZE];
    uint32_t ocr = 0;

    memset(sentinel, 0x5a, sizeof(sentinel));
    s->fd = g_file_open_tmp("emmc-test-XXXXXX", &s->path, NULL);
    g_assert_cmpint(s->fd, >=, 0);
    g_assert_cmpint(ftruncate(s->fd, USER_OFFSET + USER_SIZE), ==, 0);
    g_assert_cmpint(pwrite(s->fd, sentinel, sizeof(sentinel), USER_OFFSET),
                    ==, sizeof(sentinel));
    s->qts = qtest_initf("-machine pc -nodefaults "
                        "-device sdhci-pci,id=sdhci,addr=04.0,sd-spec-version=3 "
                        "-device emmc,id=emmc,drive=d0,boot-partition-size=%u,"
                        "rpmb-partition-size=%u%s "
                        "-drive if=none,id=d0,file=%s,format=raw",
                        BOOT_SIZE, RPMB_SIZE, cid_option, s->path);
    s->bus = qpci_new_pc(s->qts, NULL);
    s->dev = qpci_device_find(s->bus, QPCI_DEVFN(4, 0));
    g_assert_nonnull(s->dev);
    s->bar = qpci_iomap(s->dev, 0, NULL);
    qpci_device_enable(s->dev);
    qpci_io_writeb(s->dev, s->bar, 0x2f, 1);
    qpci_io_writew(s->dev, s->bar, 0x2c, 7);
    qpci_io_writeb(s->dev, s->bar, 0x29, 0x0f);
    qpci_io_writew(s->dev, s->bar, 0x34, 0xffff);
    qpci_io_writew(s->dev, s->bar, 0x36, 0xffff);
    emmc_command(s, 0, 0, false, 0, false);
    for (unsigned i = 0; i < 100 && !(ocr & (1U << 31)); i++) {
        ocr = emmc_command(s, 1, 0x40ff8000, false, 0, false);
        qtest_clock_step(s->qts, 1000000);
    }
    g_assert_cmphex(ocr & (1U << 31), !=, 0);
    s->high_capacity = ocr & (1U << 30);
    emmc_command(s, 2, 0, false, 0, false);
    emmc_command(s, 3, 1U << 16, false, 0, false);
    emmc_command(s, 7, 1U << 16, false, 0, false);
    qtest_clock_step(s->qts, 1000000);

    /* QEMU 11.0 programs the RPMB key through the card protocol. */
    emmc_select(s, 3);
    rpmb_request(frame, 1, 0);
    memset(frame + FRAME_MAC, 'A', 32);
    rpmb_send(s, frame);
    rpmb_read(s, frame, 1);
    g_assert_cmpuint(lduw_be_p(frame + FRAME_RESULT), ==, 0);
    emmc_select(s, 0);
}

static void emmc_init(EMMCTest *s)
{
    emmc_init_with_cid(s, NULL);
}

static void emmc_cleanup(EMMCTest *s)
{
    g_free(s->dev);
    qpci_free_pc(s->bus);
    qtest_quit(s->qts);
    close(s->fd);
    g_unlink(s->path);
    g_free(s->path);
}

static uint32_t emmc_address(EMMCTest *s, uint32_t address)
{
    return s->high_capacity ? address / FRAME_SIZE : address;
}

static void rpmb_sign(uint8_t *frame)
{
    const uint8_t key[32] = {
        [0 ... 31] = 'A'
    };
    GHmac *hmac = g_hmac_new(G_CHECKSUM_SHA256, key, sizeof(key));
    size_t length = 32;

    g_hmac_update(hmac, frame + FRAME_DATA, FRAME_SIZE - FRAME_DATA);
    g_hmac_get_digest(hmac, frame + FRAME_MAC, &length);
    g_hmac_unref(hmac);
}

static void rpmb_check_mac(const uint8_t *frame)
{
    uint8_t expected[FRAME_SIZE];

    memcpy(expected, frame, sizeof(expected));
    rpmb_sign(expected);
    g_assert_cmpmem(frame + FRAME_MAC, 32, expected + FRAME_MAC, 32);
}

static void test_rpmb_read_bounds(void)
{
    EMMCTest s = {};
    uint8_t frame[2 * FRAME_SIZE];

    emmc_init(&s);
    emmc_select(&s, 3);
    rpmb_request(frame, 4, RPMB_BLOCKS - 1);
    rpmb_send(&s, frame);
    rpmb_read(&s, frame, 1);
    g_assert_cmpuint(lduw_be_p(frame + FRAME_RESULT), ==, 0);
    rpmb_request(frame, 4, RPMB_BLOCKS);
    rpmb_send(&s, frame);
    rpmb_read(&s, frame, 1);
    g_assert_cmpuint(lduw_be_p(frame + FRAME_RESULT), ==, 4);
    rpmb_check_mac(frame);
    rpmb_request(frame, 4, RPMB_BLOCKS - 1);
    rpmb_send(&s, frame);
    rpmb_read(&s, frame, 2);
    for (unsigned i = 0; i < 2; i++) {
        g_assert_cmpuint(lduw_be_p(frame + i * FRAME_SIZE + FRAME_RESULT),
                         ==, 4);
        rpmb_check_mac(frame + i * FRAME_SIZE);
        for (unsigned j = 0; j < 256; j++) {
            g_assert_cmpuint(frame[i * FRAME_SIZE + FRAME_DATA + j], ==, 0);
        }
    }
    emmc_cleanup(&s);
}

static void test_rpmb_read_restart(void)
{
    EMMCTest s = {};
    uint8_t frame[2 * FRAME_SIZE];

    emmc_init(&s);
    emmc_select(&s, 3);
    rpmb_request(frame, 4, RPMB_BLOCKS - 1);
    rpmb_send(&s, frame);
    rpmb_read(&s, frame, 1);
    g_assert_cmpuint(lduw_be_p(frame + FRAME_RESULT), ==, 0);
    /* A new CMD18 must check its full count without another request frame. */
    rpmb_read(&s, frame, 2);
    for (unsigned i = 0; i < 2; i++) {
        g_assert_cmpuint(lduw_be_p(frame + i * FRAME_SIZE + FRAME_RESULT),
                         ==, 4);
        rpmb_check_mac(frame + i * FRAME_SIZE);
    }
    emmc_cleanup(&s);
}

static void test_rpmb_write_bounds(void)
{
    EMMCTest s = {};
    uint8_t frame[FRAME_SIZE];
    uint8_t sentinel[FRAME_SIZE];

    emmc_init(&s);
    emmc_select(&s, 3);
    for (unsigned counter = 0; counter < 2; counter++) {
        rpmb_request(frame, 3, RPMB_BLOCKS - 1 + counter);
        memset(frame + FRAME_DATA, 0xa5, 256);
        stl_be_p(frame + FRAME_COUNTER, counter);
        stw_be_p(frame + FRAME_COUNT, 1);
        rpmb_sign(frame);
        rpmb_send(&s, frame);
        rpmb_request(frame, 5, 0);
        rpmb_send(&s, frame);
        rpmb_read(&s, frame, 1);
        g_assert_cmpuint(lduw_be_p(frame + FRAME_RESULT), ==, counter ? 4 : 0);
        g_assert_cmpuint(ldl_be_p(frame + FRAME_COUNTER), ==, 1);
        rpmb_check_mac(frame);
    }
    g_assert_cmpint(pread(s.fd, sentinel, sizeof(sentinel), USER_OFFSET),
                    ==, sizeof(sentinel));
    for (unsigned i = 0; i < sizeof(sentinel); i++) {
        g_assert_cmphex(sentinel[i], ==, 0x5a);
    }
    emmc_cleanup(&s);
}

static void test_boot_bounds(void)
{
    EMMCTest s = {};
    uint8_t frame[FRAME_SIZE];
    uint32_t status;

    emmc_init(&s);
    for (unsigned part = 1; part <= 2; part++) {
        emmc_select(&s, part);
        status = emmc_command(&s, 17, emmc_address(&s, BOOT_SIZE - FRAME_SIZE),
                              true, 1, true);
        g_assert_cmphex(status & ADDRESS_ERROR, ==, 0);
        emmc_fifo(&s, frame, true);
        status = emmc_command(&s, 17, emmc_address(&s, BOOT_SIZE),
                              true, 1, true);
        g_assert_cmphex(status & ADDRESS_ERROR, !=, 0);
        qpci_io_writeb(s.dev, s.bar, 0x2f, 4);
        status = emmc_command(&s, 24, emmc_address(&s, BOOT_SIZE),
                              true, 1, false);
        g_assert_cmphex(status & ADDRESS_ERROR, !=, 0);
        qpci_io_writeb(s.dev, s.bar, 0x2f, 4);
        emmc_command(&s, 35, emmc_address(&s, BOOT_SIZE - FRAME_SIZE),
                     false, 0, false);
        emmc_command(&s, 36, emmc_address(&s, BOOT_SIZE), false, 0, false);
        status = emmc_command(&s, 38, 0, false, 0, false);
        g_assert_cmphex(status & OUT_OF_RANGE, !=, 0);
    }
    emmc_cleanup(&s);
}

static void test_rpmb_requires_frames(void)
{
    EMMCTest s = {};
    const unsigned commands[] = {17, 24, 35, 36, 38};

    emmc_init(&s);
    emmc_select(&s, 3);
    for (unsigned i = 0; i < G_N_ELEMENTS(commands); i++) {
        emmc_command(&s, commands[i], 0, commands[i] == 17 || commands[i] == 24,
                     1, commands[i] == 17);
        g_assert_cmphex(qpci_io_readw(s.dev, s.bar, 0x32) & 1, !=, 0);
        qpci_io_writeb(s.dev, s.bar, 0x2f, 4);
    }
    emmc_cleanup(&s);
}

static void test_combined_reset(void)
{
    EMMCTest s = {};
    uint8_t frame[FRAME_SIZE];

    emmc_init(&s);
    emmc_command(&s, 17, 0, true, 1, true);
    g_assert_cmphex(qpci_io_readl(s.dev, s.bar, 0x24) & 2, !=, 0);
    g_assert_cmphex(qpci_io_readw(s.dev, s.bar, 0x30) & 1, !=, 0);
    /* Command and data reset bits can be requested together. */
    qpci_io_writeb(s.dev, s.bar, 0x2f, 6);
    g_assert_cmphex(qpci_io_readl(s.dev, s.bar, 0x24) & 2, ==, 0);
    g_assert_cmphex(qpci_io_readw(s.dev, s.bar, 0x30) & 1, ==, 0);
    emmc_command(&s, 17, 0, true, 1, true);
    emmc_fifo(&s, frame, true);
    for (unsigned i = 0; i < FRAME_SIZE; i++) {
        g_assert_cmphex(frame[i], ==, 0x5a);
    }
    emmc_cleanup(&s);
}

static void test_unsupported_partition(void)
{
    EMMCTest s = {};
    uint8_t frame[FRAME_SIZE];
    uint32_t status;

    emmc_init(&s);
    for (unsigned part = 4; part <= 7; part++) {
        status = emmc_command(&s, 6, 0x03b30000 | (part << 8),
                              false, 0, false);
        qtest_clock_step(s.qts, 1000000);
        emmc_command(&s, 17, 0, true, 1, true);
        emmc_fifo(&s, frame, true);
        g_assert_cmphex(status & (1U << 7), !=, 0);
        for (unsigned i = 0; i < FRAME_SIZE; i++) {
            g_assert_cmphex(frame[i], ==, 0x5a);
        }
    }
    emmc_cleanup(&s);
}

static void emmc_read_r2(EMMCTest *s, uint8_t response[16])
{
    /* SDHCI omits the CRC byte, as does Linux's raw_cid representation. */
    for (unsigned i = 0; i < 4; i++) {
        unsigned offset = 0x10 + (3 - i) * 4;
        uint32_t word = qpci_io_readl(s->dev, s->bar, offset) << 8;

        if (i != 3) {
            word |= qpci_io_readb(s->dev, s->bar, offset - 1);
        }
        stl_be_p(response + i * 4, word);
    }
}

static void test_cid(gconstpointer opaque)
{
    const char *cid = opaque;
    const uint8_t default_cid[16] = {
        0xaa, 0x01, 'X', 'Q', 'E', 'M', 'U', '!', '!', 0x01,
        0xde, 0xad, 0xbe, 0xef, 0x29, 0x00,
    };
    EMMCTest s = {};
    uint8_t expected[16], response[16];

    memcpy(expected, default_cid, sizeof(expected));
    if (cid) {
        for (unsigned i = 0; i < 15; i++) {
            expected[i] = (g_ascii_xdigit_value(cid[2 * i]) << 4) |
                          g_ascii_xdigit_value(cid[2 * i + 1]);
        }
        expected[15] = 0;
    }
    emmc_init_with_cid(&s, cid);
    for (unsigned round = 0; round < 2; round++) {
        uint32_t ocr = 0;

        if (round) {
            qtest_system_reset(s.qts);
            s.bar = qpci_iomap(s.dev, 0, NULL);
            qpci_device_enable(s.dev);
        }
        qpci_io_writeb(s.dev, s.bar, 0x2f, 1);
        qpci_io_writew(s.dev, s.bar, 0x2c, 7);
        qpci_io_writeb(s.dev, s.bar, 0x29, 0x0f);
        emmc_command(&s, 0, 0, false, 0, false);
        for (unsigned i = 0; i < 100 && !(ocr & (1U << 31)); i++) {
            ocr = emmc_command(&s, 1, 0x40ff8000, false, 0, false);
            qtest_clock_step(s.qts, 1000000);
        }
        g_assert_cmphex(ocr & (1U << 31), !=, 0);
        emmc_command(&s, 2, 0, false, 0, false);
        emmc_read_r2(&s, response);
        g_assert_cmpmem(response, sizeof(response), expected, sizeof(expected));
        emmc_command(&s, 3, 1U << 16, false, 0, false);
        emmc_command(&s, 10, 1U << 16, false, 0, false);
        emmc_read_r2(&s, response);
        g_assert_cmpmem(response, sizeof(response), expected, sizeof(expected));
    }
    if (cid) {
        QDict *reply = qtest_qmp(s.qts,
            "{'execute':'qom-get','arguments':{"
            "'path':'/machine/peripheral/emmc','property':'cid'}}");

        g_assert_cmpstr(qdict_get_str(reply, "return"), ==, cid);
        qobject_unref(reply);
    }
    emmc_cleanup(&s);
}

static void test_invalid_cid(gconstpointer opaque)
{
    const char *cid = opaque;

    if (g_test_subprocess()) {
        QTestState *qts = qtest_initf("-machine pc -nodefaults "
                                    "-device sdhci-pci,id=sdhci "
                                    "-device 'emmc,cid=%s'", cid);

        qtest_quit(qts);
        return;
    }
    g_test_trap_subprocess(NULL, 10 * G_TIME_SPAN_SECOND, 0);
    g_test_trap_assert_failed();
    g_test_trap_assert_stderr("*eMMC cid must contain exactly 32 "
                             "hexadecimal characters*");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("emmc/rpmb-read-bounds", test_rpmb_read_bounds);
    qtest_add_func("emmc/rpmb-read-restart", test_rpmb_read_restart);
    qtest_add_func("emmc/rpmb-write-bounds", test_rpmb_write_bounds);
    qtest_add_func("emmc/boot-bounds", test_boot_bounds);
    qtest_add_func("emmc/rpmb-requires-frames", test_rpmb_requires_frames);
    qtest_add_func("emmc/combined-reset", test_combined_reset);
    qtest_add_func("emmc/unsupported-partition", test_unsupported_partition);
    qtest_add_data_func("emmc/cid/default", NULL, test_cid);
    qtest_add_data_func("emmc/cid/custom", "15010043494431323310012345672900",
                        test_cid);
    qtest_add_data_func("emmc/cid/leading-zeroes",
                        "00000aBc00000aBc00000aBc00000aBc", test_cid);
    qtest_add_data_func("emmc/cid/invalid-empty", "", test_invalid_cid);
    qtest_add_data_func("emmc/cid/invalid-short",
                        "1501004349443132331001234567290", test_invalid_cid);
    qtest_add_data_func("emmc/cid/invalid-long",
                        "150100434944313233100123456729000", test_invalid_cid);
    qtest_add_data_func("emmc/cid/invalid-hex",
                        "1501004349443132331001234567290g", test_invalid_cid);
    qtest_add_data_func("emmc/cid/invalid-prefix",
                        "0x010043494431323310012345672900", test_invalid_cid);
    qtest_add_data_func("emmc/cid/invalid-newline",
                        "15010043494431323310012345672900\n", test_invalid_cid);
    return g_test_run();
}
