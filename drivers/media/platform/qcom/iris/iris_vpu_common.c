// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/soc/qcom/llcc-qcom.h>

#include "iris_core.h"
#include "iris_instance.h"
#include "iris_vpu_common.h"
#include "iris_vpu_register_defines.h"

#define AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_CONTROL	(AON_BASE_OFFS + 0x2C)
#define AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_STATUS	(AON_BASE_OFFS + 0x30)

#define VPU5_CPU_CS_BASE_OFFS			0x000D2000
#define VPU5_CPU_IC_BASE_OFFS			0x000DF000
#define VPU5_WRAPPER_BASE_OFFS			0x000E0000

static inline bool iris_vpu_uses_legacy_vpu5(struct iris_core *core)
{
	return core->iris_platform_data->legacy_vpu5;
}

static inline u32 iris_vpu_cpu_cs_base(struct iris_core *core)
{
	if (iris_vpu_uses_legacy_vpu5(core))
		return VPU5_CPU_CS_BASE_OFFS;

	return CPU_CS_BASE_OFFS;
}

static inline u32 iris_vpu_wrapper_base(struct iris_core *core)
{
	if (iris_vpu_uses_legacy_vpu5(core))
		return VPU5_WRAPPER_BASE_OFFS;

	return WRAPPER_BASE_OFFS;
}

#define CTRL_INIT				(CPU_CS_BASE_OFFS + 0x48)
#define CTRL_STATUS				(CPU_CS_BASE_OFFS + 0x4C)

#define CTRL_INIT_IDLE_MSG_BMSK			0x40000000
#define CTRL_ERROR_STATUS__M			0xfe
#define CTRL_STATUS_PC_READY			0x100

#define QTBL_INFO				(CPU_CS_BASE_OFFS + 0x50)
#define QTBL_ENABLE				BIT(0)

#define QTBL_ADDR				(CPU_CS_BASE_OFFS + 0x54)
#define CPU_CS_SCIACMDARG3			(CPU_CS_BASE_OFFS + 0x58)
#define SFR_ADDR				(CPU_CS_BASE_OFFS + 0x5C)
#define UC_REGION_ADDR				(CPU_CS_BASE_OFFS + 0x64)
#define UC_REGION_SIZE				(CPU_CS_BASE_OFFS + 0x68)

void iris_vpu_interrupt_init(struct iris_core *core)
{
	u32 wrapper_base = iris_vpu_wrapper_base(core);
	u32 mask_val;

	if (iris_vpu_uses_legacy_vpu5(core)) {
		/*
		 * Iris1 masks reserved interrupt sources at reset. Unmask only
		 * the normal A2H CPU interrupt and keep the firmware watchdog
		 * (BIT(4)) masked, as an uncleared level interrupt would stall
		 * the host CPU.
		 */
		mask_val = readl(core->reg_base + wrapper_base + 0x10);
		mask_val &= ~BIT(2);
		mask_val |= BIT(4);
	} else {
		mask_val = readl(core->reg_base + wrapper_base + 0x10);
		mask_val &= ~(WRAPPER_INTR_MASK_A2HWD_BMSK |
			      WRAPPER_INTR_MASK_A2HCPU_BMSK);
	}
	writel(mask_val, core->reg_base + wrapper_base + 0x10);
}

static void iris_vpu_setup_ucregion_memory_map(struct iris_core *core)
{
	u32 cpu_cs_base = iris_vpu_cpu_cs_base(core);
	u32 queue_size, region_size, value;
	const struct vpu_ops *vpu_ops = core->iris_platform_data->vpu_ops;

	if (iris_vpu_uses_legacy_vpu5(core))
		queue_size = ALIGN(sizeof(struct iris_hfi_legacy_queue_table_header) +
			(IFACEQ_QUEUE_SIZE * IFACEQ_NUMQ), SZ_4K);
	else
		queue_size = ALIGN(sizeof(struct iris_hfi_queue_table_header) +
			(IFACEQ_QUEUE_SIZE * IFACEQ_NUMQ), SZ_4K);

	value = (u32)core->iface_q_table_daddr;
	writel(value, core->reg_base + cpu_cs_base + 0x64);

	/* Iris hardware requires 1M queue alignment */
	region_size = ALIGN(SFR_SIZE + queue_size, SZ_1M);
	writel(region_size, core->reg_base + cpu_cs_base + 0x68);

	value = (u32)core->iface_q_table_daddr;
	writel(value, core->reg_base + cpu_cs_base + 0x54);

	writel(QTBL_ENABLE, core->reg_base + cpu_cs_base + 0x50);

	if (iris_vpu_uses_legacy_vpu5(core)) {
		/*
		 * Iris1 has a second HFI queue view for its DSP. Qualcomm's
		 * downstream SM8150 driver initializes it with the CPU queues
		 * by default even when CVP is unused.
		 */
		value = (u32)core->iface_q_table_daddr;
		writel(value, core->reg_base + cpu_cs_base + 0x34);
		writel(value, core->reg_base + cpu_cs_base + 0x38);
		writel(region_size, core->reg_base + cpu_cs_base + 0x3c);
	}

	if (core->sfr_daddr) {
		value = (u32)core->sfr_daddr + core->iris_firmware_data->core_arch;
		writel(value, core->reg_base + cpu_cs_base + 0x5c);
	}

	if (vpu_ops->program_bootup_registers)
		vpu_ops->program_bootup_registers(core);
}

int iris_vpu_boot_firmware(struct iris_core *core)
{
	u32 cpu_cs_base = iris_vpu_cpu_cs_base(core);
	u32 ctrl_init = BIT(0), ctrl_status = 0, count = 0, max_tries = 1000;

	iris_vpu_setup_ucregion_memory_map(core);

	writel(ctrl_init, core->reg_base + cpu_cs_base + 0x48);
	if (!iris_vpu_uses_legacy_vpu5(core))
		writel(0x1, core->reg_base + cpu_cs_base + 0x58);

	while (!ctrl_status && count < max_tries) {
		ctrl_status = readl(core->reg_base + cpu_cs_base + 0x4c);
		if ((ctrl_status & CTRL_ERROR_STATUS__M) == 0x4) {
			dev_err(core->dev, "invalid setting for uc_region\n");
			return -EINVAL;
		}

		usleep_range(50, 100);
		count++;
	}

	if (count >= max_tries) {
		dev_err(core->dev, "error booting up iris firmware\n");
		return -ETIME;
	}

	if (iris_vpu_uses_legacy_vpu5(core))
		return 0;

	writel(HOST2XTENSA_INTR_ENABLE, core->reg_base + cpu_cs_base + 0x148);
	if (!core->iris_platform_data->no_rpmh)
		writel(0x0, core->reg_base + cpu_cs_base + 0x168);

	return 0;
}

void iris_vpu_raise_interrupt(struct iris_core *core)
{
	if (iris_vpu_uses_legacy_vpu5(core))
		writel(BIT(15), core->reg_base + VPU5_CPU_IC_BASE_OFFS + 0x18);
	else
		writel(1 << CPU_IC_SOFTINT_H2A_SHFT, core->reg_base + CPU_IC_SOFTINT);
}

void iris_vpu_clear_interrupt(struct iris_core *core)
{
	u32 cpu_cs_base = iris_vpu_cpu_cs_base(core);
	u32 wrapper_base = iris_vpu_wrapper_base(core);
	u32 wd_intr_mask = core->iris_platform_data->wd_intr_mask;
	u32 intr_status, mask;

	intr_status = readl(core->reg_base + wrapper_base + 0x0c);
	mask = BIT(2) | CTRL_INIT_IDLE_MSG_BMSK;
	if (iris_vpu_uses_legacy_vpu5(core))
		mask |= BIT(4);
	else
		mask |= wd_intr_mask ? : BIT(3);

	if (intr_status & mask)
		core->intr_status |= intr_status;

	writel(CLEAR_XTENSA2HOST_INTR, core->reg_base + cpu_cs_base + 0x1c);
	if (iris_vpu_uses_legacy_vpu5(core))
		writel(intr_status, core->reg_base + wrapper_base + 0x14);
}

int iris_vpu_watchdog(struct iris_core *core, u32 intr_status)
{
	u32 watchdog_mask = iris_vpu_uses_legacy_vpu5(core) ? BIT(4) :
			    core->iris_platform_data->wd_intr_mask;

	if (intr_status & watchdog_mask) {
		dev_err(core->dev, "received watchdog interrupt\n");
		return -ETIME;
	}

	return 0;
}

int iris_vpu_prepare_pc(struct iris_core *core)
{
	u32 wfi_status, idle_status, pc_ready;
	u32 ctrl_status, val = 0;
	int ret;

	if (iris_vpu_uses_legacy_vpu5(core))
		return -EAGAIN;

	ctrl_status = readl(core->reg_base + CTRL_STATUS);
	pc_ready = ctrl_status & CTRL_STATUS_PC_READY;
	idle_status = ctrl_status & BIT(30);
	if (pc_ready)
		return 0;

	wfi_status = readl(core->reg_base + WRAPPER_TZ_CPU_STATUS);
	wfi_status &= BIT(0);
	if (!wfi_status || !idle_status)
		goto skip_power_off;

	ret = core->hfi_sys_ops->sys_pc_prep(core);
	if (ret)
		goto skip_power_off;

	ret = readl_poll_timeout(core->reg_base + CTRL_STATUS, val,
				 val & CTRL_STATUS_PC_READY, 250, 2500);
	if (ret)
		goto skip_power_off;

	ret = readl_poll_timeout(core->reg_base + WRAPPER_TZ_CPU_STATUS,
				 val, val & BIT(0), 250, 2500);
	if (ret)
		goto skip_power_off;

	return 0;

skip_power_off:
	ctrl_status = readl(core->reg_base + CTRL_STATUS);
	wfi_status = readl(core->reg_base + WRAPPER_TZ_CPU_STATUS);
	wfi_status &= BIT(0);
	dev_err(core->dev, "skip power collapse, wfi=%#x, idle=%#x, pcr=%#x, ctrl=%#x)\n",
		wfi_status, idle_status, pc_ready, ctrl_status);

	return -EAGAIN;
}

int iris_vpu_power_off_controller(struct iris_core *core)
{
	u32 val = 0;
	int ret;

	writel(MSK_SIGNAL_FROM_TENSILICA | MSK_CORE_POWER_ON, core->reg_base + CPU_CS_X2RPMH);

	if (!core->iris_platform_data->no_aon) {
		writel(REQ_POWER_DOWN_PREP, core->reg_base + AON_WRAPPER_MVP_NOC_LPI_CONTROL);

		ret = readl_poll_timeout(core->reg_base + AON_WRAPPER_MVP_NOC_LPI_STATUS,
					 val, val & BIT(0), 200, 2000);
		if (ret)
			goto disable_power;
	}

	writel(REQ_POWER_DOWN_PREP, core->reg_base + WRAPPER_IRIS_CPU_NOC_LPI_CONTROL);

	ret = readl_poll_timeout(core->reg_base + WRAPPER_IRIS_CPU_NOC_LPI_STATUS,
				 val, val & BIT(0), 200, 2000);
	if (ret)
		goto disable_power;

	writel(0x0, core->reg_base + WRAPPER_DEBUG_BRIDGE_LPI_CONTROL);

	ret = readl_poll_timeout(core->reg_base + WRAPPER_DEBUG_BRIDGE_LPI_STATUS,
				 val, val == 0, 200, 2000);
	if (ret)
		goto disable_power;

	writel(CTL_AXI_CLK_HALT | CTL_CLK_HALT,
	       core->reg_base + WRAPPER_TZ_CTL_AXI_CLOCK_CONFIG);
	writel(RESET_HIGH, core->reg_base + WRAPPER_TZ_QNS4PDXFIFO_RESET);
	writel(0x0, core->reg_base + WRAPPER_TZ_QNS4PDXFIFO_RESET);
	writel(0x0, core->reg_base + WRAPPER_TZ_CTL_AXI_CLOCK_CONFIG);

disable_power:
	iris_disable_unprepare_clock(core, IRIS_AHB_CLK);
	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);

	return 0;
}

void iris_vpu_power_off_hw(struct iris_core *core)
{
	if (!iris_vpu_uses_legacy_vpu5(core))
		dev_pm_genpd_set_hwmode(core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN], false);
	iris_disable_unprepare_clock(core, IRIS_BSE_HW_CLK);
	iris_disable_unprepare_clock(core, IRIS_HW_AHB_CLK);
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN]);
}

void iris_vpu_power_off(struct iris_core *core)
{
	int i;

	if (!core->vpu_powered)
		return;
	core->vpu_powered = false;

	if (core->llcc_active) {
		for (i = ARRAY_SIZE(core->llcc_slices) - 1; i >= 0; i--) {
			if (core->llcc_slices[i]) {
				llcc_slice_deactivate(core->llcc_slices[i]);
				llcc_slice_putd(core->llcc_slices[i]);
				core->llcc_slices[i] = NULL;
			}
		}
		core->llcc_active = false;
		core->syscache_set = false;
	}

	core->iris_platform_data->vpu_ops->power_off_hw(core);
	iris_opp_set_rate(core->dev, 0);
	core->iris_platform_data->vpu_ops->power_off_controller(core);
	iris_unset_icc_bw(core);

	if (!iris_vpu_watchdog(core, core->intr_status))
		disable_irq(core->irq);
}

int iris_vpu_power_on_controller(struct iris_core *core)
{
	u32 rst_tbl_size = core->iris_platform_data->clk_rst_tbl_size;
	int ret;

	ret = iris_enable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);
	if (ret)
		return ret;

	ret = reset_control_bulk_reset(rst_tbl_size, core->resets);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_AXI_CLK);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_CTRL_CLK);
	if (ret)
		goto err_disable_axi_clock;

	ret = iris_prepare_enable_clock(core, IRIS_AHB_CLK);
	if (ret && ret != -ENOENT)
		goto err_disable_ctrl_clock;

	return 0;

err_disable_ctrl_clock:
	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
err_disable_axi_clock:
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
err_disable_power:
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);

	return ret;
}

int iris_vpu_power_on_hw(struct iris_core *core)
{
	int ret;

	ret = iris_enable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN]);
	if (ret)
		return ret;

	ret = iris_prepare_enable_clock(core, IRIS_HW_CLK);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_HW_AHB_CLK);
	if (ret && ret != -ENOENT)
		goto err_disable_hw_clock;

	ret = iris_prepare_enable_clock(core, IRIS_BSE_HW_CLK);
	if (ret && ret != -ENOENT)
		goto err_disable_hw_ahb_clock;

	return 0;

err_disable_hw_ahb_clock:
	iris_disable_unprepare_clock(core, IRIS_HW_AHB_CLK);
err_disable_hw_clock:
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
err_disable_power:
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN]);

	return ret;
}

int iris_vpu5_power_on_controller(struct iris_core *core)
{
	struct device *pd_dev = core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN];
	u32 rst_tbl_size = core->iris_platform_data->clk_rst_tbl_size;
	int ret, i;

	ret = pm_runtime_resume_and_get(pd_dev);
	if (ret < 0)
		return ret;

	for (i = 0; i < rst_tbl_size; i++) {
		ret = reset_control_assert(core->resets[i].rstc);
		if (ret)
			goto err_disable_power;
		usleep_range(150, 250);
		ret = reset_control_deassert(core->resets[i].rstc);
		if (ret)
			goto err_disable_power;
	}

	ret = iris_prepare_enable_clock(core, IRIS_AXI1_CLK);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_AXI_CLK);
	if (ret)
		goto err_disable_bus_clock;

	ret = iris_prepare_enable_clock(core, IRIS_CTRL_CLK);
	if (ret)
		goto err_disable_axi_clock;

	return 0;

err_disable_axi_clock:
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
err_disable_bus_clock:
	iris_disable_unprepare_clock(core, IRIS_AXI1_CLK);
err_disable_power:
	pm_runtime_put_sync(pd_dev);
	return ret;
}

int iris_vpu5_power_off_controller(struct iris_core *core)
{
	struct device *pd_dev = core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN];

	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI1_CLK);
	pm_runtime_put_sync(pd_dev);

	return 0;
}

int iris_vpu5_power_on_hw(struct iris_core *core)
{
	struct device *pd_dev = core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN];
	struct device *aux_pd_dev = NULL;
	int ret;

	if (core->pmdomain_tbl->num_pds > IRIS_AUX_HW_POWER_DOMAIN)
		aux_pd_dev = core->pmdomain_tbl->pd_devs[IRIS_AUX_HW_POWER_DOMAIN];

	ret = pm_runtime_resume_and_get(pd_dev);
	if (ret < 0)
		return ret;

	if (aux_pd_dev) {
		ret = pm_runtime_resume_and_get(aux_pd_dev);
		if (ret < 0)
			goto err_disable_power;
	}

	ret = iris_prepare_enable_clock(core, IRIS_HW_AHB_CLK);
	if (ret)
		goto err_disable_aux_power;

	if (aux_pd_dev) {
		ret = iris_prepare_enable_clock(core, IRIS_AUX_HW_AHB_CLK);
		if (ret)
			goto err_disable_hw_axi_clock;
	}

	ret = iris_prepare_enable_clock(core, IRIS_HW_CLK);
	if (ret)
		goto err_disable_aux_hw_axi_clock;

	if (aux_pd_dev) {
		ret = iris_prepare_enable_clock(core, IRIS_AUX_HW_CLK);
		if (ret)
			goto err_disable_hw_clock;
	}

	return 0;

err_disable_hw_clock:
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
err_disable_aux_hw_axi_clock:
	if (aux_pd_dev)
		iris_disable_unprepare_clock(core, IRIS_AUX_HW_AHB_CLK);
err_disable_hw_axi_clock:
	iris_disable_unprepare_clock(core, IRIS_HW_AHB_CLK);
err_disable_aux_power:
	if (aux_pd_dev)
		pm_runtime_put_sync(aux_pd_dev);
err_disable_power:
	pm_runtime_put_sync(pd_dev);
	return ret;
}

void iris_vpu5_power_off_hw(struct iris_core *core)
{
	struct device *pd_dev = core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN];
	struct device *aux_pd_dev = NULL;

	if (core->pmdomain_tbl->num_pds > IRIS_AUX_HW_POWER_DOMAIN)
		aux_pd_dev = core->pmdomain_tbl->pd_devs[IRIS_AUX_HW_POWER_DOMAIN];

	if (aux_pd_dev)
		iris_disable_unprepare_clock(core, IRIS_AUX_HW_CLK);
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
	if (aux_pd_dev)
		iris_disable_unprepare_clock(core, IRIS_AUX_HW_AHB_CLK);
	iris_disable_unprepare_clock(core, IRIS_HW_AHB_CLK);

	if (aux_pd_dev)
		pm_runtime_put_sync(aux_pd_dev);
	pm_runtime_put_sync(pd_dev);
}

int iris_vpu_set_hwmode(struct iris_core *core)
{
	if (iris_vpu_uses_legacy_vpu5(core))
		return 0;

	writel(CORE_BRIDGE_SW_RESET | CORE_BRIDGE_HW_RESET_DISABLE,
	       core->reg_base + CPU_CS_AHB_BRIDGE_SYNC_RESET);
	writel(CORE_BRIDGE_HW_RESET_DISABLE, core->reg_base + CPU_CS_AHB_BRIDGE_SYNC_RESET);
	writel(0x0, core->reg_base + CPU_CS_AHB_BRIDGE_SYNC_RESET);

	return dev_pm_genpd_set_hwmode(core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN], true);
}

int iris_vpu_switch_to_hwmode(struct iris_core *core)
{
	return core->iris_platform_data->vpu_ops->set_hwmode(core);
}

int iris_vpu35_vpu4x_power_off_controller(struct iris_core *core)
{
	u32 clk_rst_tbl_size = core->iris_platform_data->clk_rst_tbl_size;
	bool handshake_done, handshake_busy;
	u32 count = 0, val = 0;
	int ret;

	writel(MSK_SIGNAL_FROM_TENSILICA | MSK_CORE_POWER_ON, core->reg_base + CPU_CS_X2RPMH);

	writel(REQ_POWER_DOWN_PREP, core->reg_base + WRAPPER_IRIS_CPU_NOC_LPI_CONTROL);

	ret = readl_poll_timeout(core->reg_base + WRAPPER_IRIS_CPU_NOC_LPI_STATUS,
				 val, val & BIT(0), 200, 2000);
	if (ret)
		goto disable_power;

	writel(0, core->reg_base + WRAPPER_IRIS_CPU_NOC_LPI_CONTROL);

	/* Retry up to 1000 times as recommended by hardware documentation */
	do {
		/* set MNoC to low power */
		writel(REQ_POWER_DOWN_PREP, core->reg_base +
		       AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_CONTROL);
		usleep_range(10, 20);
		val = readl(core->reg_base + AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_STATUS);

		handshake_done = val & NOC_LPI_STATUS_DONE;
		handshake_busy = val & (NOC_LPI_STATUS_DENY | NOC_LPI_STATUS_ACTIVE);

		if (handshake_done || !handshake_busy)
			break;

		writel(0, core->reg_base + AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_CONTROL);
		usleep_range(10, 20);

	} while (++count < 1000);

	if (!handshake_done && handshake_busy)
		dev_err(core->dev, "LPI handshake timeout\n");

	ret = readl_poll_timeout(core->reg_base + AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_STATUS,
				 val, val & BIT(0), 200, 2000);
	if (ret)
		goto disable_power;

	writel(0, core->reg_base + AON_WRAPPER_MVP_VIDEO_CTL_NOC_LPI_CONTROL);

	writel(0, core->reg_base + WRAPPER_DEBUG_BRIDGE_LPI_CONTROL);

	readl_poll_timeout(core->reg_base + WRAPPER_DEBUG_BRIDGE_LPI_STATUS,
			   val, val == 0, 200, 2000);

disable_power:
	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
	iris_disable_unprepare_clock(core, IRIS_CTRL_FREERUN_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI1_CLK);

	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);

	reset_control_bulk_reset(clk_rst_tbl_size, core->resets);

	return 0;
}

int iris_vpu35_vpu4x_power_on_controller(struct iris_core *core)
{
	int ret;

	ret = iris_enable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);
	if (ret)
		return ret;

	ret = iris_prepare_enable_clock(core, IRIS_AXI1_CLK);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_CTRL_FREERUN_CLK);
	if (ret)
		goto err_disable_axi1_clk;

	ret = iris_prepare_enable_clock(core, IRIS_CTRL_CLK);
	if (ret)
		goto err_disable_ctrl_free_clk;

	return 0;

err_disable_ctrl_free_clk:
	iris_disable_unprepare_clock(core, IRIS_CTRL_FREERUN_CLK);
err_disable_axi1_clk:
	iris_disable_unprepare_clock(core, IRIS_AXI1_CLK);
err_disable_power:
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);

	return ret;
}

void iris_vpu35_vpu4x_program_bootup_registers(struct iris_core *core)
{
	writel(0x1, core->reg_base + WRAPPER_IRIS_VCODEC_VPU_WRAPPER_SPARE_0);
}

u64 iris_vpu2_calculate_frequency(struct iris_inst *inst, size_t data_size)
{
	struct platform_inst_caps *caps = inst->core->iris_platform_data->inst_caps;
	struct v4l2_format *inp_f = inst->fmt_src;
	u32 mbs_per_second, mbpf, height, width;
	unsigned long vpp_freq, vsp_freq;
	u32 fps = inst->frame_rate;

	width = max(inp_f->fmt.pix_mp.width, inst->crop.width);
	height = max(inp_f->fmt.pix_mp.height, inst->crop.height);

	mbpf = NUM_MBS_PER_FRAME(height, width);
	mbs_per_second = mbpf * fps;

	vpp_freq = mbs_per_second * caps->mb_cycles_vpp;

	/* 21 / 20 is overhead factor */
	vpp_freq += vpp_freq / 20;
	vsp_freq = mbs_per_second * caps->mb_cycles_vsp;

	/* 10 / 7 is overhead factor */
	vsp_freq += ((fps * data_size * 8) * 10) / 7;

	return max(vpp_freq, vsp_freq);
}

u64 iris_vpu3x_vpu4x_calculate_frequency(struct iris_inst *inst, size_t data_size)
{
	struct platform_inst_caps *caps = inst->core->iris_platform_data->inst_caps;
	struct v4l2_format *inp_f = inst->fmt_src;
	u32 height, width, mbs_per_second, mbpf;
	u64 fw_cycles, fw_vpp_cycles;
	u64 vsp_cycles, vpp_cycles;
	u32 fps = inst->frame_rate;

	width = max(inp_f->fmt.pix_mp.width, inst->crop.width);
	height = max(inp_f->fmt.pix_mp.height, inst->crop.height);

	mbpf = NUM_MBS_PER_FRAME(height, width);
	mbs_per_second = mbpf * fps;

	fw_cycles = fps * caps->mb_cycles_fw;
	fw_vpp_cycles = fps * caps->mb_cycles_fw_vpp;

	vpp_cycles = mult_frac(mbs_per_second, caps->mb_cycles_vpp, (u32)inst->fw_caps[PIPE].value);
	/* 21 / 20 is minimum overhead factor */
	vpp_cycles += max(div_u64(vpp_cycles, 20), fw_vpp_cycles);

	/* 1.059 is multi-pipe overhead */
	if (inst->fw_caps[PIPE].value > 1)
		vpp_cycles += div_u64(vpp_cycles * 59, 1000);

	/* 1.05 is VPP FW overhead */
	if (inst->fw_caps[STAGE].value == STAGE_2)
		vpp_cycles += div_u64(vpp_cycles * 5, 100);

	vsp_cycles = fps * data_size * 8;
	vsp_cycles = div_u64(vsp_cycles, 2);
	/* VSP FW overhead 1.05 */
	vsp_cycles = div_u64(vsp_cycles * 21, 20);

	if (inst->fw_caps[STAGE].value == STAGE_1)
		vsp_cycles = vsp_cycles * 3;

	return max3(vpp_cycles, vsp_cycles, fw_cycles);
}

int iris_vpu_power_on(struct iris_core *core)
{
	u32 freq;
	int ret, opp_ret;

	core->vpu_powered = true;

	ret = iris_set_icc_bw(core, INT_MAX);
	if (ret)
		goto err;

	ret = iris_opp_set_rate(core->dev, ULONG_MAX);
	if (ret)
		goto err_unvote_icc;

	ret = core->iris_platform_data->vpu_ops->power_on_controller(core);
	if (ret)
		goto err_opp;

	if (!iris_vpu_uses_legacy_vpu5(core)) {
		ret = core->iris_platform_data->vpu_ops->power_on_hw(core);
		if (ret)
			goto err_power_off_ctrl;
	}

	freq = core->power.clk_freq ? core->power.clk_freq :
				      (u32)ULONG_MAX;

	iris_opp_set_rate(core->dev, freq);

	if (iris_vpu_uses_legacy_vpu5(core)) {
		ret = core->iris_platform_data->vpu_ops->power_on_hw(core);
		if (ret)
			goto err_clear_opp;
	}

	if (core->iris_platform_data->vpu_ops->set_preset_registers)
		core->iris_platform_data->vpu_ops->set_preset_registers(core);
	else
		iris_vpu_set_preset_registers(core);

	if (core->iris_platform_data->vpu_ops->interrupt_init)
		core->iris_platform_data->vpu_ops->interrupt_init(core);
	else
		iris_vpu_interrupt_init(core);
	core->intr_status = 0;
	enable_irq(core->irq);

	return 0;

err_clear_opp:
	iris_opp_set_rate(core->dev, 0);
err_power_off_ctrl:
	core->iris_platform_data->vpu_ops->power_off_controller(core);
err_opp:
	opp_ret = dev_pm_opp_set_opp(core->dev, NULL);
	if (opp_ret)
		dev_warn(core->dev, "failed to disable OPP: %d\n", opp_ret);
err_unvote_icc:
	iris_unset_icc_bw(core);
err:
	dev_err(core->dev, "power on failed\n");

	return ret;
}

void iris_vpu_set_preset_registers(struct iris_core *core)
{
	if (iris_vpu_uses_legacy_vpu5(core)) {
		/*
		 * Iris1 requires both controller clock-gating registers to be cleared
		 * after the clocks are enabled.  This is the sequence used by the
		 * Qualcomm SM8150 downstream driver and the legacy Venus driver.
		 */
		writel(0, core->reg_base + 0xE2010);
		writel(0, core->reg_base + 0xE2000);
		return;
	}

	writel(0x0, core->reg_base + 0xb0088);
}
