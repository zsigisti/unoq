#ifndef _DEV_QCOM_H_
#define _DEV_QCOM_H_
int	qcgcc_usb_enable(void);
void	qcgcc_qusb2_reset(int assert);
void	qcgcc_usb3phy_reset(int assert);
int	qcgcc_usb3phy_clocks(void);
void	qcgcc_usb3phy_pipe(int on);
int	qmpphy_init(int node);
int	qci2c_readreg(int addr, uint8_t reg);
int	qci2c_writereg(int addr, uint8_t reg, uint8_t val);
uint32_t qcgcc_qup_enable(int se, uint32_t want);
uint32_t qcgcc_sdcc_rate(int sdcc, uint32_t want_hz);
uint32_t qcgcc_sdcc_cur(int sdcc);
void	qcgcc_sdcc_restore(int sdcc);
int	qctlmm_apply_pinctrl(int node, const char *state);
void	qctlmm_gpio_out(int pin, int on);
void	qctlmm_gpio_attach(void);
int	qcsmmu_bypass(int iommu_phandle, uint32_t sid);
int	qusb2phy_init(int node);
void	qcsmmu_report(void);
int	qcsmmu_dma_direct(int iommu_phandle, uint32_t sid, int *cbp);
int	qcsmmu_dma_new(int iommu_phandle, uint32_t sid, uint32_t mask);
uint32_t qcsmmu_cb_fault(int cb, uint64_t *far, int clear);
int	qcrpm_write(uint32_t type, uint32_t id, const uint32_t *kv, int nkv);
int	qcrpm_gone(const char *who);	/* a processor has stopped */
int	qcrpm_supply_enable(int node, const char *name);
int64_t	qcscm_pil(int cmd, int arginfo, uint64_t a0, uint64_t a1, uint64_t a2,
	    uint64_t res[3]);
int64_t	qcscm_assign_mem(paddr_t pa, size_t len, const uint32_t *from,
	    int nfrom, const uint32_t *to, int nto);
int	qccpufreq_mhz(void);		/* 0 = unknown */
int	qccpufreq_getperf(void);	/* 0..100, -1 = can't be set */
int	qccpufreq_setperf(int);
int	qctsens_cpu_temp(void);	/* hottest, 0.1 C; -1 none */
extern int	qci2c_ready;
void	anxsweep_start(void);
#endif
