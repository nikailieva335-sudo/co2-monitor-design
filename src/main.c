#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

#define SCD41_NODE DT_NODELABEL(scd41)
#define ATM_PR_MMHG 760.0 // Atmospheric pressure (standard)
#define TEMP_WARN_THRESHOLD_C 45.0
#define TEMP_HYSTERESIS_C      1.0

/* ------------------------------------------------------------------
 * Heater (FIT0845 via IRFZ44 on P0.20) + MCP9808 safety cut-off
 * ------------------------------------------------------------------ */
#define MCP9808_NODE         DT_NODELABEL(mcp9808)
#define SAFETY_PERIOD_MS     250
#define STATUS_LOG_EVERY_N   4        /* status line every 4 x 250 ms = 1 s */

/* Temperatures in milli-degrees */
#define HEATER_CUTOFF_MC     45000    /* >= 45 C: heater OFF + alert */
#define HEATER_RESUME_MC     42000    /* < 42 C: heater may resume */
#define HEATER_TARGET_ON_MC  39000    /* normal control: heat below 39 C */
#define HEATER_TARGET_OFF_MC 40000    /* normal control: stop above 40 C */
#define HEATER_MAX_DUTY_PCT  50       /* never run the 5 W heater at full power */

/* Sensor sanity checks */
#define TEMP_VALID_MIN_MC    (-20000)
#define TEMP_VALID_MAX_MC    100000
#define TEMP_MAX_STEP_MC     2000     /* > 2 C change in 250 ms = implausible */
#define FAULT_CLEAR_READS    4        /* good reads in a row to clear a fault */

#define WDT_TIMEOUT_MS       2000     /* safety thread hangs -> chip resets */

enum heater_state {
	HEATER_NORMAL,    /* temperature OK, normal on/off control */
	HEATER_OVERTEMP,  /* tripped at 45 C, waiting to cool below 42 C */
	HEATER_FAULT,     /* sensor problem, heater forced OFF */
};

static const char *const state_names[] = {
	[HEATER_NORMAL]   = "NORMAL",
	[HEATER_OVERTEMP] = "OVERTEMP",
	[HEATER_FAULT]    = "FAULT",
};

static const struct pwm_dt_spec heater =
	PWM_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), heater);

/* Split milli-degrees into sign, whole and fractional parts for printing */
static inline int32_t abs_mc(int32_t mc) { return mc < 0 ? -mc : mc; }
#define MC_FMT       "%s%d.%03d C"
#define MC_ARGS(mc)  ((mc) < 0 ? "-" : ""), (int)(abs_mc(mc) / 1000), \
		     (int)(abs_mc(mc) % 1000)

static int heater_set_pct(uint32_t pct)
{
	uint32_t pulse = (uint32_t)(((uint64_t)heater.period * pct) / 100U);

	return pwm_set_pulse_dt(&heater, pulse);
}

static int watchdog_start(const struct device *wdt)
{
	struct wdt_timeout_cfg cfg = {
		.window = { .min = 0, .max = WDT_TIMEOUT_MS },
		.callback = NULL,
		.flags = WDT_FLAG_RESET_SOC,
	};
	int ch;

	if (!device_is_ready(wdt)) {
		return -ENODEV;
	}

	ch = wdt_install_timeout(wdt, &cfg);
	if (ch < 0) {
		return ch;
	}

	/* Pause while halted by the debugger so breakpoints don't reset */
	int rc = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);

	return (rc < 0) ? rc : ch;
}

static void safety_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const struct device *mcp9808 = DEVICE_DT_GET(MCP9808_NODE);
	const struct device *wdt = DEVICE_DT_GET(DT_ALIAS(watchdog0));
	enum heater_state state = HEATER_NORMAL;
	bool heating = false;
	bool have_last = false;
	int32_t last_mc = 0;
	int good_reads = 0;
	uint32_t loop = 0;

	if (!pwm_is_ready_dt(&heater)) {
		LOG_ERR("Heater PWM not ready - heater disabled");
		return;
	}
	heater_set_pct(0);

	if (!device_is_ready(mcp9808)) {
		LOG_ERR("MCP9808 not ready (check wiring / I2C address 0x18) - heater disabled");
		return; /* heater stays OFF */
	}
	LOG_INF("MCP9808 ready: %s", mcp9808->name);

	int wdt_ch = watchdog_start(wdt);

	if (wdt_ch < 0) {
		LOG_WRN("Watchdog not started (%d)", wdt_ch);
	}

	LOG_INF("Heater control: target %d-%d C, cut-off %d C, resume < %d C, max duty %d%%",
		HEATER_TARGET_ON_MC / 1000, HEATER_TARGET_OFF_MC / 1000,
		HEATER_CUTOFF_MC / 1000, HEATER_RESUME_MC / 1000,
		HEATER_MAX_DUTY_PCT);

	while (1) {
		struct sensor_value val;
		int32_t mc = 0;
		bool read_ok = false;
		const char *problem = NULL;

		/* Read and sanity-check the MCP9808 */
		int rc = sensor_sample_fetch(mcp9808);

		if (rc == 0) {
			rc = sensor_channel_get(mcp9808, SENSOR_CHAN_AMBIENT_TEMP, &val);
		}

		if (rc != 0) {
			problem = "read failed";
		} else {
			read_ok = true;
			mc = (int32_t)sensor_value_to_milli(&val);

			if (mc < TEMP_VALID_MIN_MC || mc > TEMP_VALID_MAX_MC) {
				problem = "value out of range";
			} else {
				if (have_last && abs_mc(mc - last_mc) > TEMP_MAX_STEP_MC) {
					problem = "implausible jump";
				}
				last_mc = mc;
				have_last = true;
			}
		}

		/* Update the safety state */
		if (problem != NULL) {
			good_reads = 0;
			if (state != HEATER_FAULT) {
				if (read_ok) {
					LOG_ERR("SAFETY: MCP9808 %s (" MC_FMT ") - heater OFF",
						problem, MC_ARGS(mc));
				} else {
					LOG_ERR("SAFETY: MCP9808 %s (%d) - heater OFF",
						problem, rc);
				}
			}
			state = HEATER_FAULT;
		} else if (mc >= HEATER_CUTOFF_MC) {
			if (state != HEATER_OVERTEMP) {
				LOG_WRN("ALERT: heater temperature " MC_FMT " >= %d C - heater OFF",
					MC_ARGS(mc), HEATER_CUTOFF_MC / 1000);
			}
			state = HEATER_OVERTEMP;
		} else if (state == HEATER_OVERTEMP) {
			if (mc < HEATER_RESUME_MC) {
				LOG_INF("Heater cooled to " MC_FMT " - resuming",
					MC_ARGS(mc));
				state = HEATER_NORMAL;
			}
		} else if (state == HEATER_FAULT) {
			if (++good_reads >= FAULT_CLEAR_READS) {
				LOG_INF("MCP9808 readings OK again (" MC_FMT ") - resuming",
					MC_ARGS(mc));
				state = HEATER_NORMAL;
			}
		}

		/* Heater control: on/off around the target, only when NORMAL */
		if (state == HEATER_NORMAL) {
			if (mc <= HEATER_TARGET_ON_MC) {
				heating = true;
			} else if (mc >= HEATER_TARGET_OFF_MC) {
				heating = false;
			}
		} else {
			heating = false;
		}

		uint32_t duty = heating ? HEATER_MAX_DUTY_PCT : 0;
		int pwm_rc = heater_set_pct(duty);

		if (pwm_rc != 0) {
			LOG_ERR("Heater PWM set failed: %d", pwm_rc);
		}

		/* Status line once per second */
		if ((loop++ % STATUS_LOG_EVERY_N) == 0) {
			if (read_ok) {
				LOG_INF("MCP9808 Temp: " MC_FMT " | Heater: %s %d%% | State: %s",
					MC_ARGS(mc), heating ? "ON" : "OFF", duty,
					state_names[state]);
			} else {
				LOG_INF("MCP9808 Temp: --- | Heater: OFF 0%% | State: %s",
					state_names[state]);
			}
		}

		/* Feed the watchdog only if the heater output is under control.
		 * If the PWM can't be set, let the watchdog reset the chip: P0.20
		 * then floats and the gate pull-down switches the heater off.
		 */
		if (wdt_ch >= 0 && pwm_rc == 0) {
			wdt_feed(wdt, wdt_ch);
		}

		k_msleep(SAFETY_PERIOD_MS);
	}
}


K_THREAD_DEFINE(safety_tid, 1536, safety_thread, NULL, NULL, NULL,
		K_PRIO_PREEMPT(1), 0, 0);

int main(void)
{
    struct sensor_value co2, temp, humidity;
    const struct device *scd41 = DEVICE_DT_GET(SCD41_NODE);
	bool temp_alarm = false;

	if (!device_is_ready(scd41)) {
		printk("SCD41 not ready\n");
		return -ENODEV;
	}

	printk("Sensor ready: %s\n", scd41->name);

	while (1) {
		/* Fetch sensor data */
		int rc = sensor_sample_fetch(scd41);
		if (rc != 0) {
			LOG_ERR("Failed to fetch sensor data: %d\n", rc);
			k_msleep(1000);
			continue;

		}

		sensor_channel_get(scd41, SENSOR_CHAN_CO2, &co2);
		sensor_channel_get(scd41, SENSOR_CHAN_AMBIENT_TEMP, &temp);
		sensor_channel_get(scd41, SENSOR_CHAN_HUMIDITY, &humidity);

		double co2_ppm = co2.val1 + (co2.val2 / 1000000.0);
		double co2_mmhg = (co2_ppm/1000000.0) * ATM_PR_MMHG;

		double temp_c = sensor_value_to_double(&temp);
		if (temp_c > TEMP_WARN_THRESHOLD_C) {
			LOG_WRN("High temperature: %d.%d°C (limit %d°C)",
				temp.val1, temp.val2 / 100000,
				(int)TEMP_WARN_THRESHOLD_C);
			temp_alarm = true;
		} else if (temp_alarm &&
			   temp_c < (TEMP_WARN_THRESHOLD_C - TEMP_HYSTERESIS_C)) {
			LOG_INF("Temperature back to normal: %d.%d°C",
				temp.val1, temp.val2 / 100000);
			temp_alarm = false;
		}

		int mmhg_int = (int)co2_mmhg;
		int mmhg_frac = (int)((co2_mmhg - mmhg_int) * 10000);

		LOG_INF("CO2: %d.%d ppm | Temp: %d.%d°C | Humidity: %d.%d%% | CO2: %d.%04d mmHg\n",
			co2.val1, co2.val2 / 100000,
			temp.val1, temp.val2 / 100000,
			humidity.val1, humidity.val2 / 100000,
			mmhg_int, mmhg_frac);

		k_msleep(5000);
	}

	return 0;
}
