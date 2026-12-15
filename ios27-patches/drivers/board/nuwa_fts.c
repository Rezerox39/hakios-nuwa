/*
 * Touch screen driver for Xiaomi 13 Pro (nuwa, Snapdragon 8 Gen 2 / SM8550):
 * STMicroelectronics FingerTip S (compatible = "st,spi", st_fts_m2.ftb) on QUP1 SE4 SPI,
 * posting samples to /dev/hakios-touch (sys/hakios.input.h).
 *
 * Enabled only with boot-arg nuwa_touch=1 (keep touchscreen=1 off on nuwa).
 *
 * Hardware map from nuwa.dtb:
 *   TLMM:   0x0f100000 (pinctrl@f000000 + 0x100000)
 *   SPI:    qupv3_se4_spi (bit-banged mode 0 on GPIO44 MISO, 45 MOSI, 46 CLK, 47 CS)
 *   Reset:  GPIO24 (active low)
 *   IRQ:    GPIO25 (active low, level-triggered)
 *   Power:  ldob12 (vdd / iovdd, 1.8 V) and ldom6 (avdd, 3.2 V) via RPMh VRM
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
#define printf hakios_tl

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	sleep_us(ms * 1000);
}

static vm_offset_t tlmm, rsc, cmd_db;

/* ---- TLMM GPIO --------------------------------------------------------------------------------- */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)
#define PULL_NONE               0
#define PULL_DOWN               1
#define PULL_UP                 3

#define PIN_MISO                44      /* qup1_se4_l0 */
#define PIN_MOSI                45      /* qup1_se4_l1 */
#define PIN_CLK                 46      /* qup1_se4_l2 */
#define PIN_CS                  47      /* qup1_se4_l3 */
#define PIN_RESET               24      /* low = in reset */
#define PIN_IRQ                 25      /* low = event ready */

static void
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	wr(GPIO_CFG(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0));
}

static void
gpio_set(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static bool
gpio_get(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
gpio_output(unsigned pin, bool high, unsigned pull, unsigned ma)
{
	gpio_set(pin, high);
	gpio_configure(pin, 0, pull, ma, true);
}

/* ---- RPMh VRM regulators ----------------------------------------------------------------------- */

#define CMD_DB_PHYS             0x81c60000UL
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x17a20000UL
#define RSC_SIZE                0x10000UL
#define RSC_TCS_BASE            0xd00

static struct {
	uint32_t wait_for_completion, control, status, cmd_enable, msgid, addr, data, cmd_stride;
} tcs_reg;

#define TCS(reg)                (rsc + RSC_TCS_BASE + (reg))
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_CONTROL_ENABLE      (1u << 16)
#define TCS_CONTROL_TRIGGER     (1u << 24)
#define MSGID_WRITE_4_BYTES     0x10008
#define MSGID_RESPONSE          0x100

#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		printf("nuwa_fts: no command database (magic %02x %02x %02x %02x)\n",
		    db->magic[0], db->magic[1], db->magic[2], db->magic[3]);
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->count > 512 ||
		    sizeof(*db) + slave->header_offset + slave->count * sizeof(*entry) > CMD_DB_SIZE) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

static bool
rpmh_wait(uint32_t reg, uint32_t mask, uint32_t value, const char *what)
{
	for (int i = 0; i < 2000; i++) {
		if ((rd(TCS(reg)) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	printf("nuwa_fts: RPMh timeout waiting for %s (reg %#x = %#x)\n", what, reg, rd(TCS(reg)));
	return false;
}

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_enable = rd(TCS(TCS_IRQ_ENABLE));
	bool done;

	for (int i = 0; rd(TCS(tcs_reg.status)) == 0; i++) {
		if (i > 2000) {
			printf("nuwa_fts: RPMh command slots stay busy\n");
			return false;
		}
		sleep_us(100);
	}
	wr(TCS(tcs_reg.control), rd(TCS(tcs_reg.control)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(tcs_reg.control), rd(TCS(tcs_reg.control)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	for (unsigned i = 0; i < count; i++) {
		wr(TCS(tcs_reg.msgid + tcs_reg.cmd_stride * i), MSGID_WRITE_4_BYTES | MSGID_RESPONSE);
		wr(TCS(tcs_reg.addr + tcs_reg.cmd_stride * i), address[i]);
		wr(TCS(tcs_reg.data + tcs_reg.cmd_stride * i), data[i]);
	}
	wr(TCS(tcs_reg.wait_for_completion), (1u << count) - 1);
	wr(TCS(tcs_reg.cmd_enable), (1u << count) - 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable | 1);
	wr(TCS(tcs_reg.control), TCS_CONTROL_ENABLE);
	wr(TCS(tcs_reg.control), TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER);

	done = rpmh_wait(TCS_IRQ_STATUS, 1, 1, "request");
	wr(TCS(tcs_reg.control), rd(TCS(tcs_reg.control)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(tcs_reg.control), rd(TCS(tcs_reg.control)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(tcs_reg.cmd_enable), 0);
	wr(TCS(tcs_reg.wait_for_completion), 0);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable);
	return done;
}

static bool
rpmh_enable_ldo(const char *name, uint32_t mv)
{
	uint32_t base = rpmh_address(name);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { mv, 1, VRM_MODE_LDO_HPM };

	if (base == 0 || (base >> 16 & 0xf) != 4) {
		printf("nuwa_fts: RPMh regulator \"%s\" not found (addr %#x)\n", name, base);
		return false;
	}
	if (!rpmh_write(address, data, 3)) {
		return false;
	}
	printf("nuwa_fts: enabled %s (%u mV) at %#x\n", name, mv, base);
	return true;
}

static void
supplies_on(void)
{
	uint32_t id = rd(rsc), major = (id >> 16) & 0xff;

	if (major >= 3) {
		tcs_reg.wait_for_completion = 0x20; tcs_reg.control = 0x24; tcs_reg.status = 0x28; tcs_reg.cmd_enable = 0x2c;
		tcs_reg.msgid = 0x34; tcs_reg.addr = 0x38; tcs_reg.data = 0x3c; tcs_reg.cmd_stride = 24;
	} else {
		tcs_reg.wait_for_completion = 0x10; tcs_reg.control = 0x14; tcs_reg.status = 0x18; tcs_reg.cmd_enable = 0x1c;
		tcs_reg.msgid = 0x30; tcs_reg.addr = 0x34; tcs_reg.data = 0x38; tcs_reg.cmd_stride = 20;
	}
	hakios_rpmh_lock();
	(void)rpmh_enable_ldo("ldob12", 1800);
	(void)rpmh_enable_ldo("ldom6", 3200);
	hakios_rpmh_unlock();
}

/* ---- Bit-banged SPI mode 0 --------------------------------------------------------------------- */

static void
spi_init(void)
{
	gpio_output(PIN_CS, true, PULL_UP, 6);
	gpio_output(PIN_CLK, false, PULL_DOWN, 6);
	gpio_output(PIN_MOSI, false, PULL_DOWN, 6);
	gpio_configure(PIN_MISO, 0, PULL_DOWN, 2, false);
}

static void
spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	sleep_us(20);
	gpio_set(PIN_CS, false);
	for (int i = 0; i < 8; i++) {
		(void)gpio_get(PIN_CS);
	}
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0xff, in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			gpio_set(PIN_MOSI, (out >> bit) & 1);
			(void)gpio_get(PIN_MOSI);
			gpio_set(PIN_CLK, true);
			in = (uint8_t)((in << 1) | gpio_get(PIN_MISO));
			gpio_set(PIN_CLK, false);
		}
		if (rx) {
			rx[i] = in;
		}
	}
	gpio_set(PIN_CS, true);
}

/* ---- STMicroelectronics FingerTip S (FTS5) protocol -------------------------------------------- */

#define FTS_CMD_FIFO_READALL    0x87
#define FTS_CMD_SCAN_MODE       0xA0
#define FTS_SCAN_MODE_ACTIVE    0x00
#define FTS_EVT_SIZE            8

#define EVT_ID_NOEVENT          0x00
#define EVT_ID_CONTROLLER_READY 0x03
#define EVT_ID_ENTER_POINT      0x13
#define EVT_ID_MOTION_POINT     0x23
#define EVT_ID_LEAVE_POINT      0x33

static uint32_t fts_xmax = 14399;
static uint32_t fts_ymax = 31999;
static uint32_t fts_dump = 25;
static uint32_t fts_touch_dump = 10;

static void
fts_write(const uint8_t *cmd, uint32_t len)
{
	spi_transfer(cmd, NULL, len);
	sleep_us(200);
}

static void
fts_read_fifo_event(uint8_t ev[FTS_EVT_SIZE])
{
	/* SPI FIFO read: [0]=0x87 cmd, [1]=dummy byte, [2..9]=8-byte FIFO event */
	uint8_t tx[2 + FTS_EVT_SIZE] = { FTS_CMD_FIFO_READALL, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	uint8_t rx[2 + FTS_EVT_SIZE];

	spi_transfer(tx, rx, sizeof(tx));
	memcpy(ev, rx + 2, FTS_EVT_SIZE);
}

static uint8_t
fts_read_hw_reg(uint8_t reg_low)
{
	uint8_t tx[7] = { 0xFB, 0x20, 0x00, 0x00, reg_low, 0xff, 0xff };
	uint8_t rx[7] = { 0 };

	spi_transfer(tx, rx, sizeof(tx));
	return rx[6];
}

static void
fts_set_scan_active(void)
{
	uint8_t flush[3] = { 0xA4, 0x00, 0x01 };
	uint8_t cmd1[7] = { 0xFA, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00 };
	uint8_t off[3] = { FTS_CMD_SCAN_MODE, FTS_SCAN_MODE_ACTIVE, 0x00 };
	uint8_t thp_off[3] = { 0xC0, 0x21, 0x01 };
	uint8_t on[3] = { FTS_CMD_SCAN_MODE, FTS_SCAN_MODE_ACTIVE, 0x01 };

	fts_write(flush, sizeof(flush));
	sleep_ms(10);
	fts_write(cmd1, sizeof(cmd1));
	fts_write(off, sizeof(off));
	sleep_ms(10);
	fts_write(thp_off, sizeof(thp_off));
	sleep_ms(10);
	fts_write(cmd1, sizeof(cmd1));
	fts_write(on, sizeof(on));
	sleep_ms(12);
}

static void
fts_dump_sysinfo(void)
{
	uint8_t load[3] = { 0xA4, 0x06, 0x00 };
	uint8_t tx[4 + 24] = { 0xA7, 0x00, 0x00, 0x00 };
	uint8_t rx[4 + 24] = { 0 };

	fts_write(load, sizeof(load));
	sleep_ms(10);
	spi_transfer(tx, rx, sizeof(tx));
	printf("nuwa_fts: sysinfo %02x %02x %02x %02x  %02x %02x %02x %02x  %02x %02x %02x %02x  %02x %02x %02x %02x\n",
	    rx[4], rx[5], rx[6], rx[7], rx[8], rx[9], rx[10], rx[11],
	    rx[12], rx[13], rx[14], rx[15], rx[16], rx[17], rx[18], rx[19]);
}

static void
fts_thread(__unused void *param, __unused wait_result_t wr_res)
{
	uint32_t poll_us = 4000;
	uint8_t ev[FTS_EVT_SIZE];

	(void)PE_parse_boot_argn("nuwa_poll_us", &poll_us, sizeof(poll_us));
	(void)PE_parse_boot_argn("nuwa_xmax", &fts_xmax, sizeof(fts_xmax));
	(void)PE_parse_boot_argn("nuwa_ymax", &fts_ymax, sizeof(fts_ymax));
	(void)PE_parse_boot_argn("nuwa_dump", &fts_dump, sizeof(fts_dump));
	if (poll_us < 1000) {
		poll_us = 1000;
	}

	supplies_on();
	sleep_ms(30);
	spi_init();
	gpio_configure(PIN_IRQ, 0, PULL_UP, 2, false);

	/* Hardware reset pulse */
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	sleep_ms(15);
	gpio_set(PIN_RESET, true);
	sleep_ms(200);

	/* Drain initial boot events */
	for (int i = 0; i < 16; i++) {
		fts_read_fifo_event(ev);
		if (ev[0] == EVT_ID_NOEVENT || ev[0] == 0xff) {
			break;
		}
		printf("nuwa_fts: init ev %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
	}

	fts_dump_sysinfo();
	fts_set_scan_active();
	printf("nuwa_fts: active (poll %u us, xmax %u, ymax %u, irq=%d, ier=0x%02x, icr=0x%02x, crc=0x%02x)\n",
	    poll_us, fts_xmax, fts_ymax, gpio_get(PIN_IRQ),
	    fts_read_hw_reg(0x29), fts_read_hw_reg(0x2D), fts_read_hw_reg(0x78));

	uint32_t irq_logs = 20;
	uint32_t touch_count = 0;
	bool prev_irq_low = false;
	uint8_t last_idle_ev0 = 0xAA;
	for (uint32_t idle = 0;; idle++) {
		bool irq_low = !gpio_get(PIN_IRQ);
		if (irq_low && !prev_irq_low && irq_logs > 0) {
			irq_logs--;
			printf("nuwa_fts: irq->low (idle=%u)\n", idle);
		}
		prev_irq_low = irq_low;
		if (touch_count == 0 && (idle == 500 || idle == 1500 || idle == 2500 || idle == 5000)) {
			uint8_t ier = fts_read_hw_reg(0x29);
			uint8_t icr = fts_read_hw_reg(0x2D);
			uint8_t hdm_tx[12] = { 0xA6, 0x00, 0x00, 0xff };
			uint8_t hdm_rx[12] = { 0 };
			spi_transfer(hdm_tx, hdm_rx, sizeof(hdm_tx));
			printf("nuwa_fts: heartbeat (idle=%u, irq=%d, id=%02x%02x, ier=0x%02x, icr=0x%02x, fifo0=0x%02x, hdm=%02x%02x%02x%02x)\n",
			    idle, gpio_get(PIN_IRQ),
			    fts_read_hw_reg(0x00), fts_read_hw_reg(0x01),
			    ier, icr, last_idle_ev0,
			    hdm_rx[4], hdm_rx[5], hdm_rx[6], hdm_rx[7]);
		}
		if (irq_low || (idle % 10) == 0) {
			for (int n = 0; n < 32; n++) {
				uint8_t id, finger;
				uint32_t x, y, sx, sy, type;

				fts_read_fifo_event(ev);
				id = ev[0];
				if (id == EVT_ID_NOEVENT || id == 0xff) {
					last_idle_ev0 = id;
					break;
				}
				if (id != 0x43 && fts_touch_dump > 0) {
					fts_touch_dump--;
					printf("nuwa_fts: touch ev %02x %02x %02x %02x %02x %02x %02x %02x\n",
					    ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
				} else if (fts_dump > 0) {
					fts_dump--;
					printf("nuwa_fts: ev %02x %02x %02x %02x %02x %02x %02x %02x\n",
					    ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
				}
				if (id == EVT_ID_ENTER_POINT) {
					type = HAKIOS_TOUCH_DOWN;
				} else if (id == EVT_ID_MOTION_POINT) {
					type = HAKIOS_TOUCH_MOVE;
				} else if (id == EVT_ID_LEAVE_POINT) {
					type = HAKIOS_TOUCH_UP;
				} else {
					continue;
				}

				finger = (ev[1] & 0xF0) >> 4;
				x = ((uint32_t)ev[3] << 8) | ev[2];
				y = ((uint32_t)ev[5] << 8) | ev[4];
				if (x > fts_xmax) {
					x = fts_xmax;
				}
				if (y > fts_ymax) {
					y = fts_ymax;
				}
				sx = x * 65535u / fts_xmax;
				sy = y * 65535u / fts_ymax;
				touch_count++;
				hakios_touch_post(type, finger, sx, sy);

				if ((ev[7] & 0x1F) == 0) {
					break;
				}
			}
		}
		sleep_us(poll_us);
	}
}

void
nuwa_fts_init(void)
{
	static bool initialized = false;
	thread_t thread;

	if (initialized) {
		return;
	}
	initialized = true;

	int32_t ts = 0, nt = 0;
	(void)PE_parse_boot_argn("nuwa_touch", &nt, sizeof(nt));
	(void)PE_parse_boot_argn("touchscreen", &ts, sizeof(ts));
	if (nt <= 0 && ts <= 0) {
		return;
	}
	printf("nuwa_fts: init (touchscreen=%d, nuwa_touch=%d)\n", ts, nt);
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	if (tlmm == 0 || rsc == 0 || cmd_db == 0) {
		printf("nuwa_fts: ml_io_map failed\n");
		return;
	}
	if (kernel_thread_start(fts_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
