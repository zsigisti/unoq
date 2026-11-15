#ifndef _DEV_QCOM_H_
#define _DEV_QCOM_H_
int	qcgcc_usb_enable(void);
void	qcgcc_qusb2_reset(int assert);
int	qcsmmu_bypass(int iommu_phandle, uint32_t sid);
int	qusb2phy_init(int node);
void	qcsmmu_report(void);
#endif
