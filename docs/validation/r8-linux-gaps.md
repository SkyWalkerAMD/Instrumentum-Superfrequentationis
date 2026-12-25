# R8 Linux 逐项盘点

由 [盘点脚本](../../analysis/tools/inventory-r8-linux.py) 生成。参见[还原计划](../r8-recovery-plan.md)和[机器清单](r8-linux-inventory.json)。

## 主窗口初始动作

按新版 Linux 菜单顺序排列，最后列出未挂接项。状态引用 R7 双版本功能台账。地址为原 ELF 虚拟地址。形态差异按屏蔽相对寻址后的指令字节判断，目标差异按直接外部边的已定义符号列表判断。未检出差异仍需复验下游逻辑。构造列只摘录直接调用且有 Qt 元数据的类，去重并排除 Q 前缀。

### Board Functions

| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |
|---|---|---|---|---|---|
| `actionECSMBUS` | ECSMBUS | `0x8e5260` → `0x905d80` | 未检出 | ecsmb_window | 部分或关联 |
| `actionVRM` | Raw VRM | `0x8e7e70` → `0x908bf0` | 形态、目标序列 | vrmread_free, vrmread_free_ecram, vrmread, vrmzenith, vrmread_am5 | 部分或关联 |
| `actionASP1405_1400` | ASUS VRM | `0x8e5650` → `0x906170` | 未检出 | asusvrm | 待评估 |
| `actionFIVR_VTargets` | FIVR VTargets | `0x8e56c0` → `0x9061e0` | 未检出 | fivr_vtargets | 待评估 |
| `actionASUS_ClockGen` | ASUS ClockGen | `0x8e5730` → `0x906250` | 未检出 | clkgen | 待评估 |
| `actionZenith_SOC_VRM` | Zenith SOC VRM | `0x8e57a0` → `0x9062c0` | 未检出 | zenithsoc | 待评估 |
| `actionRaw_SA_VRM` | Raw SA VRM | `0x8e52d0` → `0x905df0` | 未检出 | rawvrm_window3 | 待评估 |
| `actionBIOS` | BIOS | `0x8e5880` → `0x9063a0` | 未检出 | bios | 待评估 |
| `actionNCT_SIO` | NCT SIO | `0x8e58f0` → `0x906410` | 未检出 | nct_sio | 待评估 |
| `actionPCH_SMBUS` | PCH SMBUS | `0x8e5a90` → `0x9065b0` | 未检出 | pchsmbus | 部分或关联 |
| `actionPECI` | PECI | `0x8e5b00` → `0x906620` | 未检出 | peci | 待评估 |
| `actionSB_RMI` | SB RMI | `0x8e5b70` → `0x906690` | 未检出 | sbrmi2 | 待评估 |
| `actionEZValues` | EZValues | `0x8e5be0` → `0x906700` | 未检出 | ezvalues | 待评估 |
| `actionIR3520_on_PCH` | IR3520 on PCH | `0x8e7660` → `0x9083e0` | 未检出 | rawvrm_window4 | 待评估 |
| `actionMPS_on_ECSMB` | MPS on ECSMB | `0x8e6180` → `0x906ca0` | 未检出 | mps2971 | 待评估 |
| `actionDOS_Items` | DOS Items | `0x8e6470` → `0x906f90` | 未检出 | dos | 待评估 |
| `actionV_LATCH` | V_LATCH | `0x8e64e0` → `0x907000` | 未检出 | vlatch | 待评估 |
| `actionADL_MB` | Intel Z MB | `0x8e6550` → `0x907070` | 形态、目标序列 | adl_mb, arl_mb, nvl_mb2, nvl_mb3, nvl_mb, nvl_tuners | 部分或关联 |
| `actionV_Clamp` | V_Clamp | `0x8ed510` → `0x90e780` | 形态、目标序列 | v_clamp3, v_clamp2 | 待评估 |
| `actionOSC_Clamp` | OSC Clamp | `0x8ed870` → `0x90eb20` | 未检出 | osc_clamp2 | 待评估 |
| `actionUSB_OSC2` | USB OSC | `0x8e6780` → `0x907390` | 未检出 | mainwindow4 | 待评估 |
| `actionDDR5_SPD` | DDR5 SPD | `0x8ee150` → `0x90f400` | 未检出 | ddr5_spd | 部分或关联 |
| `actionAM5_MB_2` | AM5/TR5 MB | `0x8ee5f0` → `0x90f8a0` | 形态、目标序列 | tr5_mb2, gpt_mb, tr5_mb, am5_vrm_module, am5_mb4, am5_mb3 | 部分或关联 |
| `actionGet_AC_LL` | Get AC LL | `0x8eee00` → `0x910130` | 未检出 | — | 待评估 |
| `actionVar_EDC` | Customized Algos | `0x8eff60` → `0x911290` | 未检出 | dyn_edc | 待评估 |
| `actionW790_MB` | Intel W MB | `0x8f0120` → `0x911450` | 未检出 | w790_mb, w790_vrm_module, w890_mb, w890_vrm_module | 部分或关联 |
| `actionRing_DOS` | Ring DOS | `0x8f03c0` → `0x9116f0` | 未检出 | ringdos | 待评估 |
| `actionSerial_Mon` | Serial Mon | `0x8e6b10` → `0x907720` | 未检出 | serial_mon | 本体未还原 |
| `actionDRAM_RGB` | DRAM RGB | `0x8f0580` → `0x9118b0` | 未检出 | dimm_rgb | 本体未还原 |
| `actionFan_Control` | Fan Control | `0x8e6b80` → `0x907790` | 未检出 | fan_control | 待评估 |
| `actionCryo_Cooler` | Cryo Cooler | `0x8e6d20` → `0x907930` | 未检出 | intel_cryo_cooler | 本体未还原 |
| `actionFlash_EC` | Flash EC | `0x8e7300` → `0x907f10` | 未检出 | flashec | 待评估 |
| `actionHeavy_DOS` | Heavy DOS | `0x8e71b0` → `0x907dc0` | 未检出 | heavy_dos | 待评估 |
| `actionSlip_Stream_EC` | Slip Stream EC | `0x8e7220` → `0x907e30` | 未检出 | slipstream_ec | 待评估 |
| `actionForce_Sensor` | Force Sensor | `0x8e7540` → `0x908150` | 目标序列 | NVLPressureChartWidget | 本体未还原 |

### CPU

| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |
|---|---|---|---|---|---|
| `AMDcpu` | AMD | `0x8e5490` → `0x905fb0` | 未检出 | cpufunctions | 部分或关联 |
| `actionIntel_HEDT` | Intel HEDT | `0x8e5500` → `0x906020` | 未检出 | intel_hedt_window | 待评估 |
| `actionVF_Points` | VF Points | `0x8ea930` → `0x90bb50` | 形态、目标序列 | vf_points_arl, vfpoints_ring, vf_points_nvl, vfpoints | 部分或关联 |
| `actionSet_Affinity` | Benching Affinity | `0x8e5810` → `0x906330` | 未检出 | affinity | 待评估 |
| `actionAMD_Monitor` | AMD Monitor | `0x8e5c50` → `0x906770` | 未检出 | amd_am3, amd_am4 | 部分或关联 |
| `actionAMD_By_Core_Use` | AMD By Core Use | `0x8eaf70` → `0x90c200` | 未检出 | amd_bycore | 待评估 |
| `actionAMD_XFR_Simulator` | AMD XFR Simulator | `0x8eb1c0` → `0x90c450` | 未检出 | xfr_sim | 待评估 |
| `actionAMD_OC_Slipper` | AMD OC Slipper | `0x8eb420` → `0x90c6b0` | 未检出 | slip | 待评估 |
| `actionPower_Freq_Chart` | Power Freq Chart | `0x8e6030` → `0x906b50` | 未检出 | mainwindow2 | 待评估 |
| `actionOCTVB` | OCTVB | `0x8eb690` → `0x90c920` | 形态、目标序列 | octvb5, octvb3, octvb4, octvb | 待评估 |
| `actionClk_Stretch_Detect` | Clk Stretch Detect | `0x8eb920` → `0x90cb90` | 未检出 | clkstretch | 待评估 |
| `actionIntel_Perf_Bais` | Intel Perf Bais | `0x8ebae0` → `0x90cd50` | 未检出 | intel_perfbias, arl_perf_bias, gnr_sp_perf_bias | 部分或关联 |
| `actionWHEA_Monitor` | WHEA Monitor | `0x8e6710` → `0x907320` | 未检出 | whea_monitor | 本体未还原 |
| `actionAMD_UMC` | AMD UMC | `0x8ee430` → `0x90f6e0` | 未检出 | amd_umc | 部分或关联 |
| `actionDDR5_PMIC_2` | DDR5 PMIC | `0x8eea10` → `0x90fd40` | 未检出 | pmic_amd, pmic | 待评估 |
| `actionBT_Control` | BT Control | `0x8e6930` → `0x907540` | 未检出 | Chat | 待评估 |
| `actionRW_MSR` | RW MSR | `0x8e6d90` → `0x9079a0` | 未检出 | rw_msr | 部分或关联 |
| `actionRW_IOPort` | RW IOPort | `0x8e7290` → `0x907ea0` | 未检出 | rw_ioport | 待评估 |
| `actionRW_PCI` | RW PCI | `0x8e6e70` → `0x907a80` | 未检出 | rw_pci | 部分或关联 |
| `actionRW_Memory` | RW Memory | `0x8e6e00` → `0x907a10` | 未检出 | rw_memory | 部分或关联 |
| `actionRW_ECRAM` | RW ECRAM | `0x8e6ee0` → `0x907af0` | 未检出 | rw_ecram | 部分或关联 |
| `actionRW_OCMB` | RW OCMB | `0x8e7090` → `0x907ca0` | 未检出 | rw_ocmb_gnr, rw_ocmb | 部分或关联 |
| `actionRW_PCODE_MB` | RW PCODE_MB | `0x8e7140` → `0x907d50` | 未检出 | rw_biosmb | 待评估 |
| `actionStress_Mem` | Stress Mem | — | 未找到同名槽 | — | 待评估 |
| `actionDDR5_CKD` | DDR5 CKD / RCD | `0x8f0990` → `0x911cc0` | 未检出 | ui_ddr5_rcd, ui_ddr5_ckd | 待评估 |

### DB Query

| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |
|---|---|---|---|---|---|
| `actionIntel_HEDT_2` | Intel HEDT | `0x8e5570` → `0x906090` | 未检出 | hedt_query | 待评估 |
| `actionDie_Sense_Predict` | Die Sense Predict | `0x8e5f50` → `0x906a70` | 未检出 | diesense | 待评估 |
| `actionAMD_V_F` | AMD V/F | `0x8e5fc0` → `0x906ae0` | 未检出 | amdvf | 待评估 |
| `actionEff_Eval` | Eff Eval | `0x8e60a0` → `0x906bc0` | 未检出 | eff_cal | 待评估 |
| `actionIntel_VF` | Intel VF | `0x8e6110` → `0x906c30` | 未检出 | intelvf | 部分或关联 |
| `actionIntel_Client` | Intel Client | `0x8ecda0` → `0x90e010` | 未检出 | intel_client | 待评估 |

### Intel

| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |
|---|---|---|---|---|---|
| `actionMemory_Timings` | Memory Timings | `0x8ebd10` → `0x90cf80` | 未检出 | gnr_memtime, arl_memtime, nvl_memtime, intel_memtime, adl_timings | 部分或关联 |
| `actionMonitoring` | Monitoring | `0x8ebfa0` → `0x90d210` | 未检出 | intel_pm0, intel_pm2, intel_pm3 | 待评估 |
| `actionControls` | Controls | `0x8ec1e0` → `0x90d450` | 形态 | intel_ctl3, intel_ctl6, intel_ctl2, intel_ctl5, intel_ctl | 部分或关联 |
| `actionVF_Curve` | VF Curve | `0x8ec750` → `0x90d9c0` | 未检出 | intel_vf_curve | 部分或关联 |
| `actionCommon_DRAM_Tuners` | DRAM Tuners | `0x8ecba0` → `0x90de10` | 未检出 | dram_tuners, gnr_dram_tuners, nvl_dram_tuners | 待评估 |
| `actionDDR5_PMIC` | DDR5 PMIC | `0x8ecf60` → `0x90e1d0` | 未检出 | pmic_amd, pmic | 待评估 |
| `actionFreq_Validation` | Freq Validation | `0x8ed350` → `0x90e5c0` | 未检出 | freq_valid | 待评估 |
| `actionHGS` | HGS | `0x8edc50` → `0x90ef00` | 未检出 | intel_hgs | 待评估 |
| `actionPerf_Metrics` | Perf Metrics | `0x8eded0` → `0x90f180` | 未检出 | intel_perf_metric | 待评估 |
| `actionARC_OC` | ARC OC | `0x8e6a30` → `0x907640` | 未检出 | arc_oc | 待评估 |
| `actionARC_Monitor` | ARC Monitor | `0x8e6aa0` → `0x9076b0` | 未检出 | arc_pm0 | 本体未还原 |
| `actionDIMM_Flex` | DIMM Flex | `0x8e6f50` → `0x907b60` | 未检出 | dimm_flex, dimm_flex2, dimm_flex3 | 待评估 |
| `actionCPU_Report` | CPU Report | `0x8e7020` → `0x907c30` | 未检出 | intel_report_ui | 待评估 |

### Others

| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |
|---|---|---|---|---|---|
| `actionFont_Size` | Font Size | `0x8e75c0` → `0x9081d0` | 未检出 | FontControlWidget | 待评估 |
| `actionI3C_Master_Slave` | I3C Master Slave | `0x8e7370` → `0x907f80` | 未检出 | i3c_select_wizard | 待评估 |
| `actionCustom_Harness` | Custom Harness | `0x8e75b0` → `0x9081c0` | 未检出 | — | 待评估 |

### 未挂接

| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |
|---|---|---|---|---|---|
| `actionIntel_Mainstream` | Intel Mainstream | `0x8e55e0` → `0x906100` | 未检出 | intel_mainstream | 未挂接 |
| `actionFCH_SMBUS` | FCH SMBUS | — | 未找到同名槽 | — | 未挂接 |
| `actionAMD_Vermeer_PM` | AMD Vermeer PM | `0x8e6310` → `0x906e30` | 未检出 | amd_pm0_vermeer, amd_pm1_vermeer, amd_pm2_vermeer | 未挂接 |
| `actionUSB_OSC` | USB OSC | — | 未找到同名槽 | — | 未挂接 |
| `actionAM5_VRM_Gamer` | AM5 VRM Gamer | — | 未找到同名槽 | — | 未挂接 |

## R7 未闭环结果

每个 ID 仅出现一次。共享项列明两个平台。各组原始范围和证据路径见机器清单的 `r7.pending_groups`。

| 平台 | 分组 | ID | 结果 | 状态 |
|---|---|---|---|---|
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/0` | TCL | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/1` | tRCD | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/10` | tRTP | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/100` | Round Trip Latency MC1 CH0 R7 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/101` | Round Trip Latency MC1 CH1 R0 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/102` | Round Trip Latency MC1 CH1 R1 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/103` | Round Trip Latency MC1 CH1 R2 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/104` | Round Trip Latency MC1 CH1 R3 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/105` | Round Trip Latency MC1 CH1 R4 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/106` | Round Trip Latency MC1 CH1 R5 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/107` | Round Trip Latency MC1 CH1 R6 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/108` | Round Trip Latency MC1 CH1 R7 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/11` | tFAW | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/12` | tCKE | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/13` | tWCL | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/14` | tRDRD_sg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/15` | tRDRD_dg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/16` | tRDWR_sg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/17` | tRDWR_dg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/18` | tWRWR_sg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/19` | tWRWR_dg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/2` | tRCD WR | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/20` | tWRRD_sg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/21` | tWRRD_dg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/22` | tRDRD_dr | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/23` | tRDRD_dd | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/24` | tRDWR_dr | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/25` | tRDWR_dd | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/26` | tWRWR_dr | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/27` | tWRWR_dd | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/28` | tWRRD_dr | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/29` | tWRRD_dd | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/3` | tRP | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/30` | tRDPRE | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/31` | tWRPRE | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/32` | tPRPDEN | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/33` | tRDPDEN | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/34` | tWRPDEN | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/35` | tCPDED | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/4` | tRAS | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/5` | CMD Rate | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/6` | tRRD_sg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/66` | Dis_Opp_rd | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/67` | ACT_Enable | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/68` | PRE_Enable | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/69` | MAX_RPQ_CAS | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/7` | tRRD_dg | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/70` | Power Down | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/71` | PDWN_idle_counter | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/72` | APD | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/73` | PPD | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/74` | Global_PD | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/75` | TT_idle_counter | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/76` | dis_cke_tt | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/77` | Round Trip Latency MC0 CH0 R0 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/78` | Round Trip Latency MC0 CH0 R1 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/79` | Round Trip Latency MC0 CH0 R2 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/8` | tRFC | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/80` | Round Trip Latency MC0 CH0 R3 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/81` | Round Trip Latency MC0 CH0 R4 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/82` | Round Trip Latency MC0 CH0 R5 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/83` | Round Trip Latency MC0 CH0 R6 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/84` | Round Trip Latency MC0 CH0 R7 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/85` | Round Trip Latency MC0 CH1 R0 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/86` | Round Trip Latency MC0 CH1 R1 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/87` | Round Trip Latency MC0 CH1 R2 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/88` | Round Trip Latency MC0 CH1 R3 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/89` | Round Trip Latency MC0 CH1 R4 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/90` | Round Trip Latency MC0 CH1 R5 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/91` | Round Trip Latency MC0 CH1 R6 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/92` | Round Trip Latency MC0 CH1 R7 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/93` | Round Trip Latency MC1 CH0 R0 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/94` | Round Trip Latency MC1 CH0 R1 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/95` | Round Trip Latency MC1 CH0 R2 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/96` | Round Trip Latency MC1 CH0 R3 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/97` | Round Trip Latency MC1 CH0 R4 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/98` | Round Trip Latency MC1 CH0 R5 | 部分 |
| z790 | `adl-mmio-unmatched` | `intel_memtime/timings_adl/99` | Round Trip Latency MC1 CH0 R6 | 部分 |
| z790 | `adl-open` | `adl_timings/numeric-editor` | Numeric edit and stored-name/descriptor binding | 部分 |
| z790 | `adl-open` | `adl_timings/windows-report` | Windows field-level formatting and publication | 部分 |
| wrx90 | `ecram-write-ui` | `rw_ecram/lineEdit` | Offset Hex | 部分 |
| wrx90 | `ecram-write-ui` | `rw_ecram/lineEdit_2` | Value Hex | 部分 |
| wrx90 | `ecram-write-ui` | `rw_ecram/pushButton_2` | Write | 部分 |
| x870e | `granite-array-raw` | `granite/pm/core/0` | Core corrected model (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/core/12` | Core counter rate B (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/core/4` | Core counter rate A (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/target/0` | CCD model A (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/target/1` | CCD corrected model B (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/target/2` | CCD configuration mirror (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/target/6` | CCD counter rate A (averaged) | 部分 |
| x870e | `granite-array-raw` | `granite/pm/target/8` | CCD scaled counter rate B (averaged) | 部分 |
| x870e | `granite-common-known-raw` | `granite/pm/common/259` | Firmware target 0 configuration A (averaged) | 部分 |
| x870e | `granite-common-known-raw` | `granite/pm/common/260` | Firmware target 1 configuration A (averaged) | 部分 |
| x870e | `granite-common-known-raw` | `granite/pm/common/261` | Firmware target 0 configuration B (averaged) | 部分 |
| x870e | `granite-common-known-raw` | `granite/pm/common/262` | Firmware target 1 configuration B (averaged) | 部分 |
| x870e | `granite-common-known-raw` | `granite/pm/common/269` | Local configuration C mirror | 部分 |
| x870e | `granite-common-known-raw` | `granite/pm/common/294` | service reply value | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/10` | TjMax stored policy limit | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/11` | TjMax consumer subrecord (sample mean) | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/2` | PPT scaled consumer limit | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/270` | SMU 0xa3b4 sample maximum | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/272` | SMU 0xaedc sample maximum | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/3` | PPT consumer subrecord (sample mean) | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/4` | Slow PPT scaled consumer limit | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/5` | Slow PPT consumer subrecord (sample mean) | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/6` | Slow PPT APU-only scaled consumer limit | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/63` | EDC stored policy limit | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/7` | Slow PPT APU-only consumer subrecord (sample mean) | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/8` | TDC stored policy limit | 部分 |
| x870e | `granite-common-r7-raw` | `granite/pm/common/9` | TDC consumer subrecord (sample mean) | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/0` | PL1 | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/1` | PL2 | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/11` | OS Max Ratio | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/12` | HWP Min Ratio | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/13` | HWP Max Ratio | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/14` | BCLK Aware | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/15` | Disable Ring DownBin | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/16` | Disable TVB Clipping | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/2` | TAU | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/3` | ICCMAX | 部分 |
| z790 | `intel-ctl-selector-other` | `intel_ctl/domain_2/4` | ICCMAX Unlimit | 部分 |
| shared | `shared-unported-panel` | `shared/panel/actionARC_Monitor` | ARC Monitor | 本体未还原 |
| shared | `shared-unported-panel` | `shared/panel/actionCryo_Cooler` | Cryo Cooler | 本体未还原 |
| shared | `shared-unported-panel` | `shared/panel/actionDRAM_RGB` | DRAM RGB | 本体未还原 |
| shared | `shared-unported-panel` | `shared/panel/actionForce_Sensor` | Force Sensor | 本体未还原 |
| shared | `shared-unported-panel` | `shared/panel/actionSerial_Mon` | Serial Mon | 本体未还原 |
| shared | `shared-unported-panel` | `shared/panel/actionWHEA_Monitor` | WHEA Monitor | 本体未还原 |
| trx50 | `tr5-companion-bodies` | `tr5-fallback/companion-payload/am5_tuners` | am5_tuners tuner controls | 本体未还原 |
| trx50 | `tr5-companion-bodies` | `tr5-fallback/companion-payload/am5_vrm_module` | am5_vrm_module tuner controls | 本体未还原 |
| trx50 | `tr5_mb-enable` | `tr5_mb/checkBox` | checkBox | 部分 |
| trx50 | `tr5_mb-first-button` | `tr5_mb/pushButton` | pushButton | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit` | Vcore0 | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_12` | C1V0 | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_17` | TMC | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_2` | VSOC | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_20` | Core0 Offset | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_21` | Soc Offset | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_22` | Misc Offset | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_23` | Core1 Offset | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_3` | VDDIO | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_4` | 1.8VPLL | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_5` | Vcore1 | 部分 |
| trx50 | `tr5_mb-first_apply` | `tr5_mb/lineEdit_7` | MC Volt | 部分 |
| wrx90, trx50 | `tr5_mb2-first-button` | `tr5_mb2/pushButton` | pushButton | 部分 |
| wrx90, trx50 | `tr5_mb2-second-button` | `tr5_mb2/pushButton_2` | pushButton_2 | 部分 |
| trx50 | `trx50-capture` | `physical/trx50/readback` | Actual named-board load-line readbacks and displayed two labels | 仅缺真机 |
| trx50 | `trx50-dmi` | `physical/trx50/startup-route` | Actual board identity and startup route | 仅缺真机 |
| w790 | `w790-capture` | `physical/w790/readback` | Actual near-nominal dual-clock readback against the original W790 panel | 仅缺真机 |
| w790 | `w790-dmi` | `physical/w790/startup-route` | Actual board identity and startup route | 仅缺真机 |
| w790 | `w790-pushButton` | `w790_mb/pushButton` | First Apply | 部分 |
| w890 | `w890-board-ec` | `w890_mb/lineEdit_10` | EC / lineEdit_10 | 部分 |
| w890 | `w890-board-ec` | `w890_mb/lineEdit_11` | EC / lineEdit_11 | 部分 |
| w890 | `w890-board-ec` | `w890_mb/lineEdit_6` | EC / lineEdit_6 | 部分 |
| w890 | `w890-board-ec` | `w890_mb/lineEdit_7` | EC / lineEdit_7 | 部分 |
| w890 | `w890-board-ec` | `w890_mb/lineEdit_8` | EC / lineEdit_8 | 部分 |
| w890 | `w890-capture` | `physical/w890/readback` | Actual five EC rail replies and simultaneously displayed original labels | 仅缺真机 |
| w890 | `w890-dmi` | `physical/w890/startup-route` | Actual board identity and startup route | 仅缺真机 |
| w890 | `w890-hidden-clock` | `w890_mb/d1_5` | Hidden BCLK / d1_5 | 部分 |
| w890 | `w890-hidden-clock` | `w890_mb/d1_6` | Hidden BCLK / d1_6 | 部分 |
| w890 | `w890-hidden-clock` | `w890_mb/pushButton_7` | Hidden BCLK / pushButton_7 | 部分 |
| w890 | `w890-pushButton` | `w890_mb/pushButton` | Primary Apply | 部分 |
| w890 | `w890-pushButton_2` | `w890_mb/pushButton_2` | Secondary Apply | 部分 |
| w890 | `w890-pushButton_3` | `w890_mb/pushButton_3` | Dis OCP | 部分 |
| wrx90 | `wrx-mbec-open` | `mbec-1405/callers` | Normal callers of B3FE/B7A0/D01D | 部分 |
| wrx90 | `wrx-mbec-open` | `mbec-1405/pin` | Package pin / board net / PWM or DAC conversion | 部分 |
| wrx90 | `wrx-mbec-open` | `mbec-1405/selector` | Normal slot-5 caller of second-page selector 9D79 | 部分 |
| wrx90 | `wrx-mbec-open` | `mbec-1405/timer` | Timer0 input clock, divider and elapsed service interval | 部分 |
| wrx90 | `wrx90-capture` | `physical/wrx90/readback` | Actual stable EC bank readback against original WRX90E dialog | 仅缺真机 |
| wrx90 | `wrx90-dmi` | `physical/wrx90/startup-route` | Actual board identity and startup route | 仅缺真机 |
| x870e | `x-boot` | `granite/paired-boot` | Independent same-boot capture attribution | 仅缺真机 |
| x870e | `x-unknown` | `granite/mp5-commit` | Installed firmware and actual MP5 commit | 部分 |
| x870e | `x-unknown` | `granite/physical-core` | Physical CCD/core/OS binding | 部分 |
| x870e | `x-unknown` | `granite/runtime-calibration` | Runtime calibration source and units | 部分 |
| x870e | `x-unknown` | `granite/upstream-reply` | External producer of reply payload | 部分 |
| x870e | `x870e-capture` | `physical/x870e/readback` | Actual unmodified 2503 / 98.84.0 PM snapshot against its native layout | 仅缺真机 |
| x870e | `x870e-dmi` | `physical/x870e/startup-route` | Actual board identity and startup route | 仅缺真机 |
| z790 | `z790-capture` | `physical/z790/readback` | Physical Z790 normal read-only channel report against its Linux original page | 仅缺真机 |
| z790 | `z790-dmi` | `physical/z790/startup-route` | Actual board identity and startup route | 仅缺真机 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton` | Apply Voltage | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_10` | Toggle Dynamic Mem | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_11` | Save Profile | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_12` | Load Profile | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_13` | Synch All Overrides | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_14` | Loop Boost Curve | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_2` | Apply Ratios | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_3` | Maxout All Limits | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_4` | Write | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_5` | Apply Core | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_6` | Apply Ring | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_7` | Apply BCLK | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_8` | Apply | 部分 |
| z790 | `z790-intel-controls-clicks` | `intel_ctl/pushButton_9` | XOC | 部分 |

## 三份模块的同名函数

列中为节名、节内偏移和字节数。邮箱列表示曾进入旧版邮箱静态报告，空白不说明其他研究是否覆盖。原始哈希在应用重定位前计算。

| 函数 | 6.2 | 6.8 | 6.17 | 邮箱 | 三版原始哈希一致 |
|---|---|---|---|---|---|
| `RdCpuid` | .text+0x18c0 (194) | .text+0x19d0 (194) | .text+0x1a10 (194) |  | 否 |
| `RdCpuid_kernel` | .text+0x180 (140) | .text+0x180 (140) | .text+0x180 (140) |  | 否 |
| `RdmsrTx` | .text+0x1ad0 (145) | .text+0x1be0 (145) | .text+0x1c20 (145) |  | 否 |
| `RdmsrTx_kernel` | .text+0x1460 (106) | .text+0x1570 (106) | .text+0x15b0 (106) |  | 否 |
| `Rdtsc` | .text+0x19a0 (145) | .text+0x1ab0 (145) | .text+0x1af0 (145) |  | 否 |
| `Rdtsc_kernel` | .text+0x220 (98) | .text+0x220 (98) | .text+0x220 (98) |  | 否 |
| `ReadIoPortByte` | .text+0x2a0 (95) | .text+0x2a0 (95) | .text+0x2a0 (95) |  | 否 |
| `ReadIoPortWord` | .text+0x310 (96) | .text+0x310 (96) | .text+0x310 (96) |  | 否 |
| `Read_ECRAM` | .text+0x1720 (152) | .text+0x1830 (152) | .text+0x1870 (152) |  | 否 |
| `Read_ECRAM_BYTE` | .text+0x17d0 (216) | .text+0x18e0 (216) | .text+0x1920 (216) |  | 否 |
| `WriteIoPortByte` | .text+0x380 (93) | .text+0x380 (93) | .text+0x380 (93) |  | 否 |
| `WriteIoPortWord` | .text+0x3f0 (94) | .text+0x3f0 (94) | .text+0x3f0 (94) |  | 否 |
| `Write_ECRAM` | .text+0x1540 (144) | .text+0x1650 (144) | .text+0x1690 (144) |  | 否 |
| `Write_ECRAM_BYTE` | .text+0x15e0 (208) | .text+0x16f0 (208) | .text+0x1730 (208) |  | 否 |
| `WrmsrTx` | .text+0x1b80 (145) | .text+0x1c90 (145) | .text+0x1cd0 (145) |  | 否 |
| `WrmsrTx_kernel` | .text+0x13e0 (107) | .text+0x14f0 (107) | .text+0x1530 (107) |  | 否 |
| `amd_read_special_address32` | .text+0x10 (149) | .text+0x10 (149) | .text+0x10 (149) |  | 否 |
| `cleanup` | .text+0x1360 (103) | .text+0x1470 (103) | .text+0x14b0 (103) |  | 是 |
| `kthread_any` | .text+0x1a50 (110) | .text+0x1b60 (110) | .text+0x1ba0 (110) |  | 是 |
| `mem_read16` | .text+0xb60 (152) | .text+0xb60 (148) | .text+0xb60 (148) | 是 | 否 |
| `mem_read32` | .text+0xab0 (150) | .text+0xab0 (154) | .text+0xab0 (154) | 是 | 否 |
| `mem_read64` | .text+0xa00 (145) | .text+0xa00 (156) | .text+0xa00 (156) | 是 | 否 |
| `mem_read8` | .text+0xc10 (152) | .text+0xc10 (147) | .text+0xc10 (147) | 是 | 否 |
| `mem_write16` | .text+0xde0 (126) | .text+0xe20 (147) | .text+0xe20 (147) | 是 | 否 |
| `mem_write32` | .text+0xd50 (125) | .text+0xd70 (145) | .text+0xd70 (145) | 是 | 否 |
| `mem_write64` | .text+0xcc0 (125) | .text+0xcc0 (145) | .text+0xcc0 (145) | 是 | 否 |
| `mem_write8` | .text+0xe70 (125) | .text+0xed0 (146) | .text+0xed0 (146) | 是 | 否 |
| `mmap` | .text+0x5c0 (80) | .text+0x5c0 (80) | .text+0x5c0 (74) | 是 | 否 |
| `my_processor_cores` | .text+0xc0 (173) | .text+0xc0 (172) | .text+0xc0 (172) |  | 否 |
| `myexit` | .exit.text+0x10 (234) | .exit.text+0x10 (234) | .exit.text+0x10 (234) |  | 否 |
| `myinit` | .init.text+0x10 (330) | .init.text+0x10 (316) | .init.text+0x10 (316) |  | 否 |
| `open` | .text+0x1040 (496) | .text+0x10c0 (637) | .text+0x10e0 (655) | 是 | 否 |
| `parse_user_request` | .text+0x1c30 (2452) | .text+0x1d40 (2452) | .text+0x1d80 (2457) | 是 | 否 |
| `rdpci_function` | .text+0x620 (470) | .text+0x620 (470) | .text+0x620 (470) |  | 否 |
| `read` | .text+0x1240 (262) | .text+0x1350 (262) | .text+0x1380 (284) | 是 | 否 |
| `read_msr` | .text+0x460 (106) | .text+0x460 (106) | .text+0x460 (106) |  | 否 |
| `release` | .text+0xf00 (79) | .text+0xf80 (79) | .text+0xf80 (73) | 是 | 否 |
| `vm_close` | .text+0x560 (31) | .text+0x560 (31) | .text+0x560 (31) | 是 | 是 |
| `vm_fault` | .text+0xf60 (200) | .text+0xfe0 (197) | .text+0xfe0 (225) | 是 | 否 |
| `vm_open` | .text+0x590 (31) | .text+0x590 (31) | .text+0x590 (31) | 是 | 是 |
| `wait_ec_free` | .text+0x14e0 (73) | .text+0x15f0 (73) | .text+0x1630 (73) |  | 是 |
| `wait_obf` | .text+0x16c0 (80) | .text+0x17d0 (80) | .text+0x1810 (80) |  | 是 |
| `write` | .text+0x25e0 (410) | .text+0x26f0 (410) | .text+0x2730 (410) | 是 | 否 |
| `write_msr` | .text+0x4e0 (107) | .text+0x4e0 (107) | .text+0x4e0 (107) |  | 否 |
| `wrpci_function` | .text+0x810 (467) | .text+0x810 (467) | .text+0x810 (467) |  | 否 |
