/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TFA_H_
#define TFA_H_

/* set the limit for the container file length */
#define TFA_MAX_CNT_LENGTH (256*1024)

extern struct tfa_device **devs;

enum tfa_error {
	tfa_error_ok = 0,
	tfa_error_device,		/* no response from device */
	tfa_error_bad_param,		/* parameter not accepted */
	tfa_error_fail,			/* generic failure */
	tfa_error_noclock,		/* no clock detected */
	tfa_error_timeout,		/* a timeout occurred */
	tfa_error_dsp,			/* DSP communication failed */
	tfa_error_amp_on,		/* amp is still running */
	tfa_error_not_open,		/* the given handle is not open */
	tfa_error_in_use,		/* too many handles */
	tfa_error_buffer_too_small,	/* buffer is too small */
	tfa_error_rpc_base = 100,
	tfa_error_rpc_busy = 101,
	tfa_error_rpc_mod_id = 102,
	tfa_error_rpc_param_id = 103,
	tfa_error_rpc_invalid_cc = 104,
	tfa_error_rpc_invalid_seq = 105,
	tfa_error_rpc_invalid_param = 106,
	tfa_error_rpc_buffer_overflow = 107,
	tfa_error_rpc_calib_busy = 108,
	tfa_error_rpc_calib_failed = 109,
	tfa_error_not_implemented,
	tfa_error_not_supported,
	tfa_error_i2c_fatal,		/* fatal I2C error */
	tfa_error_i2c_nonfatal,		/* nonfatal I2C error, retries exhausted */
	tfa_error_container,		/* no or wrong container file */
	tfa_error_other = 1000,
};

enum tfa_error tfa_write_filters(struct tfa_device *tfa, int prof_idx);

struct tfa_device ** tfa_devs_create(int count);
void tfa_devs_destroy(int count);

struct tfa_device ** tfa_get_device_struct(void);

int tfa_plop_noise_interrupt(struct tfa_device *tfa, int profile, int vstep);
void tfa_lp_mode_interrupt(struct tfa_device *tfa);
void tfa_adapt_noisemode(struct tfa_device *tfa);

#endif /* TFA_H_ */
