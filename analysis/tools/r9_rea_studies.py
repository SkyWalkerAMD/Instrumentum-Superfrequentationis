#!/usr/bin/env python3
"""Pinned R9 deep-dive REA/Ghidra procedure tables for OCTool ELFs.

Every file offset is verified directly against the executable PT_LOAD and
SHT_SYMTAB of its pinned ELF (legacy_44598dc8 default + r8_75c193b7).
Never mixes shifted offsets across ELF builds; static-only verification.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import zipfile

SOURCE_SHA_44598DC8 = '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10'
SOURCE_SHA_75C193B7 = '75c193b7cff684d8ccfb5550fbfa66acbebccf036fee338dfb1ee3529f34b5d6'
DEFAULT_BINARY_PROFILE = 'legacy_44598dc8'
BINARY_PROFILES = {
    'legacy_44598dc8': {
        'asset_id': '600130240',
        'sha256': SOURCE_SHA_44598DC8,
        'label': 'octool-linux (legacy 44598dc8)',
    },
    'r8_75c193b7': {
        'asset_id': '943873114',
        'sha256': SOURCE_SHA_75C193B7,
        'label': 'octool-r8-linux (R8 75c193b7)',
    },
}
BINARY_PROFILE_NAMES = tuple(BINARY_PROFILES.keys())

R9_STUDY_NAMES = (
    'r9_d00_dispatch_bus',
    'r9_d01_board_unported',
    'r9_d02_os_devices',
    'r9_d03_rw_debug',
    'r9_d04_vrm_fan_clamp',
    'r9_d05_board_eng',
    'r9_d06_amd_oc',
    'r9_d07_intel_ctl',
    'r9_d08_intel_xoc_pm',
    'r9_d09_octvb_vf',
    'r9_d10a_ddr5_spd_pmic',
    'r9_d10b_ddr5_ckd_rcd_flex',
    'r9_d11_ui_affinity',
    'r9_d12_db_bt',
    'r9_d13_i3c_suite',
    'r9_delta_main_intel',
    'r9_delta_amd_rw',
    'r9_delta_amd_ui',
)

R9_STUDY_METADATA = {
    'r9_d00_dispatch_bus': {'domain': 'D00', 'summary': 'MainWindow dispatch, platform probes, EC/SMBus/VRM bus primitives'},
    'r9_d01_board_unported': {'domain': 'D01', 'summary': 'Board & unported panels (DRAM RGB, AM5/TR5 VRM, Force Sensor; gpt_mb/nvl_mb3/Mount Compass on r8_75c193b7)'},
    'r9_d02_os_devices': {'domain': 'D02', 'summary': 'OS-device panels (arc_pm0 IGCL, intel_cryo_cooler, serial_mon/svi_decoder, whea_monitor)'},
    'r9_d03_rw_debug': {'domain': 'D03', 'summary': 'Low-level RW_* debug tools (MSR, Memory, PCI, ECRAM, IOPort, OCMB, OCMB_GNR, BIOSMB)'},
    'r9_d04_vrm_fan_clamp': {'domain': 'D04', 'summary': 'Fan Control, V_Clamp2/3, VLatch, Raw VRM readers (vrmread*), extended NVL MB'},
    'r9_d05_board_eng': {'domain': 'D05', 'summary': 'Engineering bus tools (nct_sio, peci, sbrmi2, flashec, EC SPI flash, slipstream_ec, osc_clamp2, ecsmb)'},
    'r9_d06_amd_oc': {'domain': 'D06', 'summary': 'AMD OC deep-dive (cpufunctions apply/SMN/pstates, amdvf, amd_bycore, xfr_sim, slip, clkstretch, percore_cppc)'},
    'r9_d07_intel_ctl': {'domain': 'D07', 'summary': 'Intel Controls (intel_ctl2/3/5/6, fabric/NPU/profile handlers, nova_lake_cpu)'},
    'r9_d08_intel_xoc_pm': {'domain': 'D08', 'summary': 'Intel XOC (ADL/ARL/GNR/NVL), live PM0/2/3 monitors, HGS, Perf Metrics, HEDT, Arc OC'},
    'r9_d09_octvb_vf': {'domain': 'D09', 'summary': 'Intel OCTVB (1/3/4/5, OCTVB_NVL), V/F Points (Client/Ring/ARL/NVL), DieSense, VF Curve'},
    'r9_d10a_ddr5_spd_pmic': {'domain': 'D10a', 'summary': 'DDR5 SPD5118 decode/write (ddr5_spd, DDR5_SPD_Bin) and PMIC (pmic, pmic_amd, PMIC*, EC_PMIC2)'},
    'r9_d10b_ddr5_ckd_rcd_flex': {'domain': 'D10b', 'summary': 'DDR5 CKD/RCD (ui_ddr5_ckd/rcd, DDR5_CKD, RCDRW), DIMM Flex 1/2, multi-gen timings & dram_tuners'},
    'r9_d11_ui_affinity': {'domain': 'D11', 'summary': 'Benching Affinity (affinity, Affinity_Thread2), Power/Freq Chart (mainwindow2), plotters (mwindow4..7), FontControlWidget'},
    'r9_d12_db_bt': {'domain': 'D12', 'summary': 'Predictive DB Query (diesense, eff_cal, hedt_query, intel_client, intelvf) and Bluetooth Remote (Chat*)'},
    'r9_d13_i3c_suite': {'domain': 'D13', 'summary': 'I3C Master/Slave (true_i3c_master, I3C_MASTER, i3c_i2c_slave, I3C_SLAVE, MY_UART, bus/slave characteristics)'},
    'r9_delta_main_intel': {'domain': 'Delta-1', 'summary': 'Remaining MainWindow, intel_ctl6 & cpufunctions callee-changed semantic delta callbacks (incl. on_amdhk_start_clicked on r8_75c193b7)'},
    'r9_delta_amd_rw': {'domain': 'Delta-2', 'summary': 'Remaining amd_am3::pm0_monitor & cpufunctions Read/Write/pushButton_4/7 semantic delta callbacks'},
    'r9_delta_amd_ui': {'domain': 'Delta-3', 'summary': 'Remaining cpufunctions show_me/apply_1/pushButton_2/3/5/8 & refresh_* semantic delta callbacks (completes 46/46)'},
}

R9_STUDIES_44598DC8 = {
    'r9_d00_dispatch_bus': (
        ('0x8e4170', 'MainWindow'),
        ('0x8e7e70', 'MainWindow::on_actionVRM_triggered'),
        ('0x8ea930', 'MainWindow::on_actionVF_Points_triggered'),
        ('0x8eee00', 'MainWindow::on_actionGet_AC_LL_triggered'),
        ('0x43bc10', 'checkvrm'),
        ('0x2255b0', 'is_gpt'),
        ('0x390410', 'isit_gnr_sp'),
        ('0x4b2920', 'EC::Rd_ECRAM'),
        ('0x4b2950', 'EC::Wr_ECRAM'),
        ('0x4b7620', 'MB_SMB::SMB_RD_Byte'),
        ('0x4b9570', 'MB_SMB::SMB_WR_Byte'),
        ('0x3bcdb0', 'vrm2901::rd_vcore'),
        ('0x3bce10', 'vrm2901::wr_vcore'),
        ('0x25e2e0', 'vrm2308'),
    ),
    'r9_d01_board_unported': (
        ('0x8ee5f0', 'MainWindow::on_actionAM5_MB_2_triggered'),
        ('0x8e6550', 'MainWindow::on_actionADL_MB_triggered'),
        ('0x8f0580', 'MainWindow::on_actionDRAM_RGB_triggered'),
        ('0x7c5ab0', 'dimm_rgb::on_pushButton_2_clicked'),
        ('0x23c060', 'DRAM_RGB::set_rgb'),
        ('0x23c1e0', 'DRAM_RGB::set_rgb_array'),
        ('0x23c3c0', 'DRAM_RGB::is_present'),
        ('0x6b9200', 'am5_tuners::refresh'),
        ('0x6ba0b0', 'am5_tuners::on_pushButton_clicked'),
        ('0x6bea50', 'am5_vrm_module::refresh'),
        ('0x6c01e0', 'am5_vrm_module::on_pushButton_clicked'),
        ('0x4f2fc0', 'PressureChartWidget'),
        ('0x4f0b90', 'pressure_worker::run'),
    ),
    'r9_d02_os_devices': (
        ('0x730900', 'arc_pm0'),
        ('0x7299f0', 'arc_pm0::refresh'),
        ('0x7298a0', 'arc_pm0::rd_gpu_power'),
        ('0x836220', 'intel_cryo_cooler'),
        ('0x836dc0', 'intel_cryo_cooler::on_pushButton_clicked'),
        ('0x835840', 'intel_cryo_cooler::pm0_monitor'),
        ('0x4bc260', 'INTEL_CRYO_COOLER::heart_beat'),
        ('0x4bd8e0', 'INTEL_CRYO_COOLER::get_FwVersion'),
        ('0x9ac3a0', 'serial_mon::function'),
        ('0x4e1780', 'svi_decoder::decode'),
        ('0xa4db80', 'whea_monitor'),
        ('0xa4fdb0', 'whea_monitor::pm'),
    ),
    'r9_d03_rw_debug': (
        ('0x6a0680', 'rw_msr::refreshit'),
        ('0x6a00f0', 'rw_msr::on_pushButton_2_clicked'),
        ('0x69d960', 'rw_memory::refreshit'),
        ('0x99a4b0', 'rw_pci::refreshit'),
        ('0x698c20', 'rw_ecram::refreshit'),
        ('0x69b450', 'rw_ioport::refreshit'),
        ('0x990a40', 'rw_ocmb'),
        ('0x992a00', 'rw_ocmb::on_pushButton_2_clicked'),
        ('0x990420', 'rw_ocmb::parse_completion'),
        ('0x994eb0', 'rw_ocmb_gnr'),
        ('0x997fc0', 'rw_ocmb_gnr::on_pushButton_2_clicked'),
        ('0x6968b0', 'rw_biosmb::on_pushButton_clicked'),
        ('0x6970b0', 'rw_biosmb::on_pushButton_2_clicked'),
    ),
    'r9_d04_vrm_fan_clamp': (
        ('0x7f8b20', 'fan_control::refresh'),
        ('0x7f2b60', 'fan_control::apply_values_current_fan'),
        ('0x801a80', 'fan_control::on_pushButton_2_clicked'),
        ('0x8043f0', 'fan_control::on_pushButton_3_clicked'),
        ('0x9ece10', 'v_clamp2::refreshit'),
        ('0x9ef2e0', 'v_clamp2::on_pushButton_5_clicked'),
        ('0x9f3a80', 'v_clamp3::refreshit'),
        ('0x9f50f0', 'v_clamp3::on_pushButton_5_clicked'),
        ('0xa06210', 'vlatch::update'),
        ('0xa08600', 'vrmread::starter'),
        ('0xa0e100', 'vrmread_am5::vcore_obj_done'),
        ('0xa17050', 'vrmread_free::starter'),
        ('0xa23fc0', 'vrmzenith::starter2'),
        ('0x656730', 'nvl_mb::on_pushButton_clicked'),
    ),
    'r9_d05_board_eng': (
        ('0x927ce0', 'nct_sio::starter'),
        ('0x928d90', 'nct_sio::on_Read_button_clicked'),
        ('0x929bf0', 'nct_sio::on_Write_button_clicked'),
        ('0x9553a0', 'peci::starter'),
        ('0x957150', 'peci::on_pushButton_5_clicked'),
        ('0x958480', 'peci::on_pushButton_6_clicked'),
        ('0x9a7470', 'sbrmi2::on_Read_button_2_clicked'),
        ('0x9a5830', 'sbrmi2::on_Write_button_2_clicked'),
        ('0x56a170', 'flashec::on_pushButton_2_clicked'),
        ('0x5695e0', 'flashec::on_pushButton_3_clicked'),
        ('0x4b29e0', 'EC::start_prep_ec_flash'),
        ('0x9b5c40', 'slipstream_ec::on_pushButton_3_clicked'),
        ('0x9448f0', 'osc_clamp2::on_pushButton_clicked'),
        ('0x7e2ab0', 'ecsmb_window::on_Read_button_clicked'),
    ),
    'r9_d06_amd_oc': (
        ('0x756800', 'cpufunctions::on_pushButton_clicked'),
        ('0x75d270', 'cpufunctions::on_Read_button_clicked'),
        ('0x75efe0', 'cpufunctions::on_Write_button_clicked'),
        ('0x7552b0', 'cpufunctions::on_smnmailbox_cmd_apply_2_clicked'),
        ('0x752960', 'cpufunctions::refresh_pstates'),
        ('0x711200', 'amdvf::tr5_get_stretch'),
        ('0x706be0', 'amdvf::tr5_get_vf'),
        ('0x716be0', 'amdvf::on_pushButton_8_clicked'),
        ('0x6d1f00', 'amd_bycore::caliwhileloop'),
        ('0xa5ae00', 'xfr_sim::xfrloop'),
        ('0xa59140', 'xfr_sim::sq_loopc'),
        ('0x9b0c90', 'slip::set_freq'),
        ('0x739e30', 'clkstretch::update'),
        ('0x95a700', 'percore_cppc::refresh'),
    ),
    'r9_d07_intel_ctl': (
        ('0x8ec1e0', 'MainWindow::on_actionControls_triggered'),
        ('0x87abd0', 'intel_ctl2::refresh'),
        ('0x88ca30', 'intel_ctl2::on_pushButton_11_clicked'),
        ('0x5ba360', 'intel_ctl3::refresh'),
        ('0x5d1aa0', 'intel_ctl3::on_pushButton_11_clicked'),
        ('0x5dcb10', 'intel_ctl5::refresh'),
        ('0x5ee200', 'intel_ctl5::on_pushButton_4_clicked'),
        ('0x5e8fc0', 'intel_ctl5::apply_fabric_clicked'),
        ('0x5fb110', 'intel_ctl6::refresh'),
        ('0x609430', 'intel_ctl6::apply_fabric_clicked'),
        ('0x6152e0', 'intel_ctl6::npu_clicked'),
        ('0x615630', 'intel_ctl6::on_pushButton_11_clicked'),
        ('0x6182d0', 'intel_ctl6::on_pushButton_12_clicked'),
        ('0x2c48f0', 'nova_lake_cpu::get_lvr_rails'),
    ),
    'r9_d08_intel_xoc_pm': (
        ('0x6aec90', 'adl_xoc::on_pushButton_7_clicked'),
        ('0x510d70', 'arl_xoc::on_pushButton_7_clicked'),
        ('0x574e70', 'gnr_xoc::on_pushButton_3_clicked'),
        ('0x670330', 'nvl_xoc::refresh'),
        ('0x673040', 'nvl_xoc::on_pushButton_7_clicked'),
        ('0x8c0b00', 'intel_pm0::pm0_monitor'),
        ('0x633510', 'intel_pm2::pm1_monitor'),
        ('0x631fd0', 'intel_pm2::pm3_done'),
        ('0x63a160', 'intel_pm3::pm1_monitor'),
        ('0x638a60', 'intel_pm3::pm3_done'),
        ('0x89c820', 'intel_hgs::on_pushButton_clicked'),
        ('0x8b5f30', 'intel_perf_metric::pm0_monitor'),
        ('0x894ad0', 'intel_hedt_window::on_intelhedtskewvapply_clicked'),
        ('0x725de0', 'arc_oc::refresh'),
    ),
    'r9_d09_octvb_vf': (
        ('0x8eb690', 'MainWindow::on_actionOCTVB_triggered'),
        ('0x92dfc0', 'octvb::refreshit'),
        ('0x936e60', 'octvb3::refreshit'),
        ('0x6799a0', 'octvb4::refreshit'),
        ('0x686e70', 'octvb5::refreshit'),
        ('0x68f970', 'octvb5::on_pushButton_4_clicked'),
        ('0x38b4c0', 'OCTVB_NVL::set_percore'),
        ('0x38bc50', 'OCTVB_NVL::set_trl'),
        ('0xa023f0', 'vfpoints::show_me'),
        ('0xa03b80', 'vfpoints_ring::show_me'),
        ('0x9f8110', 'vf_points_arl::show_me'),
        ('0x9fd150', 'vf_points_nvl::show_me'),
        ('0x9bcdf0', 'target_diesense::on_pushButton_clicked'),
        ('0x8cd440', 'intel_vf_curve_helper::run'),
    ),
    'r9_d10a_ddr5_spd_pmic': (
        ('0x7b7b70', 'ddr5_spd::refresh'),
        ('0x7952b0', 'ddr5_spd::refresh2'),
        ('0x79e440', 'ddr5_spd::on_pushButton_4_clicked'),
        ('0x7c0d50', 'ddr5_spd::on_pushButton_clicked'),
        ('0x4c8170', 'DDR5_SPD_Bin::read'),
        ('0x967ca0', 'pmic::refresh_settings'),
        ('0x96c250', 'pmic::on_pushButton_clicked'),
        ('0x979a30', 'pmic_amd::pm0_monitor'),
        ('0x97ba80', 'pmic_amd::refresh_settings'),
        ('0x4c3f70', 'PMIC::threshold_string_res'),
        ('0x4c0ff0', 'PMIC::voltage_telemetry'),
        ('0x302860', 'PMIC_AMD::threshold_string_res'),
        ('0x29d400', 'EC_PMIC2::get_detect'),
    ),
    'r9_d10b_ddr5_ckd_rcd_flex': (
        ('0x511bd0', 'ui_ddr5_ckd::refresh'),
        ('0x512d90', 'ui_ddr5_ckd::apply_clicked'),
        ('0x23fc90', 'DDR5_CKD::write_ckd'),
        ('0x51e9b0', 'ui_ddr5_rcd::refresh'),
        ('0x5526f0', 'ui_ddr5_rcd::dumping_update'),
        ('0x28d530', 'RCDRW::get_contents'),
        ('0x29eaa0', 'RCDRW::set_contents'),
        ('0x28d0d0', 'RCDRW::ReadRcd'),
        ('0x558260', 'dimm_flex::refresh'),
        ('0x55a320', 'dimm_flex::on_pushButton_2_clicked'),
        ('0x55ddd0', 'dimm_flex2::refreshit'),
        ('0x50a730', 'arl_memtime::on_pushButton_clicked'),
        ('0x668560', 'nvl_memtime::on_pushButton_clicked'),
        ('0x7d0f90', 'dram_tuners::timings'),
    ),
    'r9_d11_ui_affinity': (
        ('0x6b5530', 'affinity'),
        ('0x6b3a90', 'affinity::affinitywhileloop'),
        ('0x6b4420', 'affinity::on_start_2_clicked'),
        ('0x6b2b80', 'Affinity_Thread2::run'),
        ('0x8fe1b0', 'mainwindow2'),
        ('0x8fb1f0', 'mainwindow2::handleTimeout'),
        ('0x90fb40', 'mwindow4::show_pos'),
        ('0x918010', 'mwindow5::update_pos'),
        ('0x920900', 'mwindow6::update_pos'),
        ('0x64a560', 'mwindow7::update_lines'),
        ('0x4ef790', 'FontControlWidget::applyFontSize'),
    ),
    'r9_d12_db_bt': (
        ('0x7c3530', 'diesense::on_pushButton_clicked'),
        ('0x7e9210', 'eff_cal::cal_wprime1024m'),
        ('0x7e9c60', 'eff_cal::on_pushButton_clicked'),
        ('0x815a60', 'hedt_query::get_set_x2999'),
        ('0x813d20', 'hedt_query::on_hedt_check_vfs_clicked'),
        ('0x828050', 'intel_client::on_pushButton_clicked'),
        ('0x8d95d0', 'intelvf::get_items2'),
        ('0x8dacb0', 'intelvf::get_items'),
        ('0x4e80e0', 'Chat::connectClicked'),
        ('0x4e9260', 'Chat::send_my_core_monitor'),
        ('0x4eba20', 'ChatClient::startClient'),
        ('0x4ed030', 'ChatServer::startServer'),
        ('0x4eec70', 'RemoteSelector2::serviceDiscovered'),
    ),
    'r9_d13_i3c_suite': (
        ('0x8e7370', 'MainWindow::on_actionI3C_Master_Slave_triggered'),
        ('0x9e0770', 'true_i3c_master::Apply_clicked'),
        ('0x9de460', 'true_i3c_master::clear_pending'),
        ('0x9dc1b0', 'true_i3c_master::ibied'),
        ('0x9d5680', 'true_i3c_master::mode_activated'),
        ('0x3a6d20', 'I3C_MASTER::start_transaction'),
        ('0x3a7590', 'I3C_MASTER::update_hj_role_ibi'),
        ('0x57b6e0', 'i3c_i2c_slave::refresh'),
        ('0x582b00', 'i3c_i2c_slave::clear_pending'),
        ('0x3a8e50', 'I3C_SLAVE::initialize'),
        ('0x3a9220', 'I3C_SLAVE::update_slave_status'),
        ('0x3a9c70', 'MY_UART::open_uart'),
        ('0x9d2e30', 'i3c_bus_characteristics::refresh'),
        ('0x9cfb00', 'i3c_slave_characteristics::refresh'),
    ),
    'r9_delta_main_intel': (
        ('0x8e7540', 'MainWindow::on_actionForce_Sensor_triggered'),
        ('0x8ed510', 'MainWindow::on_actionV_Clamp_triggered'),
        ('0x5fb0d0', 'intel_ctl6::on_dynamic_clicked'),
        ('0x60cd90', 'intel_ctl6::on_pushButton_clicked'),
        ('0x60da60', 'intel_ctl6::on_pushButton_5_clicked'),
        ('0x60a0b0', 'intel_ctl6::on_pushButton_8_clicked'),
        ('0x60ebf0', 'intel_ctl6::synch_alle_clicked'),
        ('0x750170', 'cpufunctions::on_per_ccx_oc_apply_3_clicked'),
        ('0x7502d0', 'cpufunctions::on_per_ccx_oc_apply_4_clicked'),
        ('0x750b70', 'cpufunctions::on_per_ccx_oc_apply_5_clicked'),
        ('0x751470', 'cpufunctions::on_per_ccx_oc_apply_7_clicked'),
    ),
    'r9_delta_amd_rw': (
        ('0x6c1210', 'amd_am3::pm0_monitor'),
        ('0x753f70', 'cpufunctions::on_pushButton_4_clicked'),
        ('0x7539a0', 'cpufunctions::on_pushButton_7_clicked'),
        ('0x74d010', 'cpufunctions::on_Read_button_2_clicked'),
        ('0x75f850', 'cpufunctions::on_Read_button_3_clicked'),
        ('0x75e1a0', 'cpufunctions::on_Write_button_2_clicked'),
        ('0x75e660', 'cpufunctions::on_Write_button_3_clicked'),
        ('0x75eb20', 'cpufunctions::on_Write_button_4_clicked'),
        ('0x74dcf0', 'cpufunctions::on_Write_button_5_clicked'),
        ('0x751220', 'cpufunctions::on_Write_button_6_clicked'),
        ('0x7607b0', 'cpufunctions::on_Write_button_7_clicked'),
    ),
    'r9_delta_amd_ui': (
        ('0x74d2d0', 'cpufunctions::show_me'),
        ('0x74e780', 'cpufunctions::on_apply_1_clicked'),
        ('0x74df70', 'cpufunctions::on_pushButton_2_clicked'),
        ('0x754710', 'cpufunctions::on_pushButton_3_clicked'),
        ('0x755080', 'cpufunctions::on_pushButton_5_clicked'),
        ('0x7651f0', 'cpufunctions::on_pushButton_8_clicked'),
        ('0x754150', 'cpufunctions::refresh_bclk'),
        ('0x74df40', 'cpufunctions::refresh_i2cports'),
        ('0x74ce40', 'cpufunctions::refresh_smb_freq'),
        ('0x761030', 'cpufunctions::refresh_smuio'),
    ),
}

R9_STUDIES_75C193B7 = {
    'r9_d00_dispatch_bus': (
        ('0x904c30', 'MainWindow'),
        ('0x908bf0', 'MainWindow::on_actionVRM_triggered'),
        ('0x90bb50', 'MainWindow::on_actionVF_Points_triggered'),
        ('0x910130', 'MainWindow::on_actionGet_AC_LL_triggered'),
        ('0x44b9e0', 'checkvrm'),
        ('0x228b80', 'is_gpt'),
        ('0x39b1e0', 'isit_gnr_sp'),
        ('0x4c2a60', 'EC::Rd_ECRAM'),
        ('0x4c2b60', 'EC::Wr_ECRAM'),
        ('0x4c7dc0', 'MB_SMB::SMB_RD_Byte'),
        ('0x4c9e40', 'MB_SMB::SMB_WR_Byte'),
        ('0x3c7b80', 'vrm2901::rd_vcore'),
        ('0x3c7c40', 'vrm2901::wr_vcore'),
        ('0x265e10', 'vrm2308'),
    ),
    'r9_d01_board_unported': (
        ('0x90f8a0', 'MainWindow::on_actionAM5_MB_2_triggered'),
        ('0x907070', 'MainWindow::on_actionADL_MB_triggered'),
        ('0x589070', 'gpt_mb::refresh'),
        ('0x589c10', 'gpt_mb::on_pushButton_clicked'),
        ('0x58a670', 'gpt_mb::on_pushButton_2_clicked'),
        ('0x67d060', 'nvl_mb3::refresh'),
        ('0x67e050', 'nvl_mb3::on_pushButton_clicked'),
        ('0x67ef60', 'nvl_mb3::on_pushButton_2_clicked'),
        ('0x667040', 'NVLPressureChartWidget'),
        ('0x666240', 'NVL_PressureChartView::updateLabels'),
        ('0x665990', 'nvl_pressure_worker::run'),
        ('0x2520c0', 'NVL_I2C_MASTER::tx_rx'),
        ('0x3cda50', 'vrm2825::wr_ocp1'),
        ('0x264480', 'vrm3701::wr_ll'),
    ),
    'r9_d02_os_devices': (
        ('0x74f490', 'arc_pm0'),
        ('0x748580', 'arc_pm0::refresh'),
        ('0x748430', 'arc_pm0::rd_gpu_power'),
        ('0x8567e0', 'intel_cryo_cooler'),
        ('0x857380', 'intel_cryo_cooler::on_pushButton_clicked'),
        ('0x855e00', 'intel_cryo_cooler::pm0_monitor'),
        ('0x4ccb00', 'INTEL_CRYO_COOLER::heart_beat'),
        ('0x4ce180', 'INTEL_CRYO_COOLER::get_FwVersion'),
        ('0x9cd6b0', 'serial_mon::function'),
        ('0x4f4270', 'svi_decoder::decode'),
        ('0xa6ed90', 'whea_monitor'),
        ('0xa70fc0', 'whea_monitor::pm'),
    ),
    'r9_d03_rw_debug': (
        ('0x6beb50', 'rw_msr::refreshit'),
        ('0x6be5c0', 'rw_msr::on_pushButton_2_clicked'),
        ('0x6bbe30', 'rw_memory::refreshit'),
        ('0x9bb7c0', 'rw_pci::refreshit'),
        ('0x6b70f0', 'rw_ecram::refreshit'),
        ('0x6b9920', 'rw_ioport::refreshit'),
        ('0x9b1d50', 'rw_ocmb'),
        ('0x9b3d10', 'rw_ocmb::on_pushButton_2_clicked'),
        ('0x9b1730', 'rw_ocmb::parse_completion'),
        ('0x9b61c0', 'rw_ocmb_gnr'),
        ('0x9b92d0', 'rw_ocmb_gnr::on_pushButton_2_clicked'),
        ('0x6b4d80', 'rw_biosmb::on_pushButton_clicked'),
        ('0x6b5580', 'rw_biosmb::on_pushButton_2_clicked'),
    ),
    'r9_d04_vrm_fan_clamp': (
        ('0x819100', 'fan_control::refresh'),
        ('0x813140', 'fan_control::apply_values_current_fan'),
        ('0x822060', 'fan_control::on_pushButton_2_clicked'),
        ('0x8249d0', 'fan_control::on_pushButton_3_clicked'),
        ('0xa0e120', 'v_clamp2::refreshit'),
        ('0xa105f0', 'v_clamp2::on_pushButton_5_clicked'),
        ('0xa14d90', 'v_clamp3::refreshit'),
        ('0xa16400', 'v_clamp3::on_pushButton_5_clicked'),
        ('0xa27420', 'vlatch::update'),
        ('0xa29810', 'vrmread::starter'),
        ('0xa2f310', 'vrmread_am5::vcore_obj_done'),
        ('0xa38260', 'vrmread_free::starter'),
        ('0xa451d0', 'vrmzenith::starter2'),
        ('0x66f940', 'nvl_mb::on_pushButton_clicked'),
    ),
    'r9_d05_board_eng': (
        ('0x949010', 'nct_sio::starter'),
        ('0x94a0c0', 'nct_sio::on_Read_button_clicked'),
        ('0x94af20', 'nct_sio::on_Write_button_clicked'),
        ('0x9766d0', 'peci::starter'),
        ('0x978480', 'peci::on_pushButton_5_clicked'),
        ('0x9797b0', 'peci::on_pushButton_6_clicked'),
        ('0x9c8780', 'sbrmi2::on_Read_button_2_clicked'),
        ('0x9c6b40', 'sbrmi2::on_Write_button_2_clicked'),
        ('0x578c60', 'flashec::on_pushButton_2_clicked'),
        ('0x5780d0', 'flashec::on_pushButton_3_clicked'),
        ('0x4c2cb0', 'EC::start_prep_ec_flash'),
        ('0x9d6f50', 'slipstream_ec::on_pushButton_3_clicked'),
        ('0x965c20', 'osc_clamp2::on_pushButton_clicked'),
        ('0x803090', 'ecsmb_window::on_Read_button_clicked'),
    ),
    'r9_d06_amd_oc': (
        ('0x775760', 'cpufunctions::on_pushButton_clicked'),
        ('0x77cd80', 'cpufunctions::on_Read_button_clicked'),
        ('0x77eb20', 'cpufunctions::on_Write_button_clicked'),
        ('0x774210', 'cpufunctions::on_smnmailbox_cmd_apply_2_clicked'),
        ('0x771880', 'cpufunctions::refresh_pstates'),
        ('0x72fd90', 'amdvf::tr5_get_stretch'),
        ('0x725770', 'amdvf::tr5_get_vf'),
        ('0x735770', 'amdvf::on_pushButton_8_clicked'),
        ('0x6f0b90', 'amd_bycore::caliwhileloop'),
        ('0xa7c010', 'xfr_sim::xfrloop'),
        ('0xa7a350', 'xfr_sim::sq_loopc'),
        ('0x9d1fa0', 'slip::set_freq'),
        ('0x7589c0', 'clkstretch::update'),
        ('0x97ba30', 'percore_cppc::refresh'),
    ),
    'r9_d07_intel_ctl': (
        ('0x90d450', 'MainWindow::on_actionControls_triggered'),
        ('0x89b190', 'intel_ctl2::refresh'),
        ('0x8acff0', 'intel_ctl2::on_pushButton_11_clicked'),
        ('0x5cf1f0', 'intel_ctl3::refresh'),
        ('0x5e6930', 'intel_ctl3::on_pushButton_11_clicked'),
        ('0x5f19a0', 'intel_ctl5::refresh'),
        ('0x603090', 'intel_ctl5::on_pushButton_4_clicked'),
        ('0x5fde50', 'intel_ctl5::apply_fabric_clicked'),
        ('0x610110', 'intel_ctl6::refresh'),
        ('0x61e4a0', 'intel_ctl6::apply_fabric_clicked'),
        ('0x62a700', 'intel_ctl6::npu_clicked'),
        ('0x62aa80', 'intel_ctl6::on_pushButton_11_clicked'),
        ('0x62d720', 'intel_ctl6::on_pushButton_12_clicked'),
        ('0x2cd730', 'nova_lake_cpu::get_lvr_rails'),
    ),
    'r9_d08_intel_xoc_pm': (
        ('0x6cd160', 'adl_xoc::on_pushButton_7_clicked'),
        ('0x51f960', 'arl_xoc::on_pushButton_7_clicked'),
        ('0x583960', 'gnr_xoc::on_pushButton_3_clicked'),
        ('0x68e9b0', 'nvl_xoc::refresh'),
        ('0x691680', 'nvl_xoc::on_pushButton_7_clicked'),
        ('0x8e10c0', 'intel_pm0::pm0_monitor'),
        ('0x6489b0', 'intel_pm2::pm1_monitor'),
        ('0x647470', 'intel_pm2::pm3_done'),
        ('0x64f600', 'intel_pm3::pm1_monitor'),
        ('0x64df00', 'intel_pm3::pm3_done'),
        ('0x8bcde0', 'intel_hgs::on_pushButton_clicked'),
        ('0x8d64f0', 'intel_perf_metric::pm0_monitor'),
        ('0x8b5090', 'intel_hedt_window::on_intelhedtskewvapply_clicked'),
        ('0x744970', 'arc_oc::refresh'),
    ),
    'r9_d09_octvb_vf': (
        ('0x90c920', 'MainWindow::on_actionOCTVB_triggered'),
        ('0x94f2f0', 'octvb::refreshit'),
        ('0x958190', 'octvb3::refreshit'),
        ('0x697fe0', 'octvb4::refreshit'),
        ('0x6a54b0', 'octvb5::refreshit'),
        ('0x6ade40', 'octvb5::on_pushButton_4_clicked'),
        ('0x396250', 'OCTVB_NVL::set_percore'),
        ('0x3969e0', 'OCTVB_NVL::set_trl'),
        ('0xa23600', 'vfpoints::show_me'),
        ('0xa24d90', 'vfpoints_ring::show_me'),
        ('0xa19420', 'vf_points_arl::show_me'),
        ('0xa1e460', 'vf_points_nvl::show_me'),
        ('0x9de100', 'target_diesense::on_pushButton_clicked'),
        ('0x8ed9f0', 'intel_vf_curve_helper::run'),
    ),
    'r9_d10a_ddr5_spd_pmic': (
        ('0x7d8150', 'ddr5_spd::refresh'),
        ('0x7b5890', 'ddr5_spd::refresh2'),
        ('0x7bea20', 'ddr5_spd::on_pushButton_4_clicked'),
        ('0x7e1330', 'ddr5_spd::on_pushButton_clicked'),
        ('0x4dad10', 'DDR5_SPD_Bin::read'),
        ('0x988fd0', 'pmic::refresh_settings'),
        ('0x98d570', 'pmic::on_pushButton_clicked'),
        ('0x99ad40', 'pmic_amd::pm0_monitor'),
        ('0x99cd90', 'pmic_amd::refresh_settings'),
        ('0x4d6b10', 'PMIC::threshold_string_res'),
        ('0x4d1fb0', 'PMIC::voltage_telemetry'),
        ('0x30d0d0', 'PMIC_AMD::threshold_string_res'),
        ('0x2a6240', 'EC_PMIC2::get_detect'),
    ),
    'r9_d10b_ddr5_ckd_rcd_flex': (
        ('0x5207c0', 'ui_ddr5_ckd::refresh'),
        ('0x521980', 'ui_ddr5_ckd::apply_clicked'),
        ('0x247530', 'DDR5_CKD::write_ckd'),
        ('0x52d4d0', 'ui_ddr5_rcd::refresh'),
        ('0x561210', 'ui_ddr5_rcd::dumping_update'),
        ('0x296170', 'RCDRW::get_contents'),
        ('0x2a78e0', 'RCDRW::set_contents'),
        ('0x295d10', 'RCDRW::ReadRcd'),
        ('0x566d50', 'dimm_flex::refresh'),
        ('0x568e10', 'dimm_flex::on_pushButton_2_clicked'),
        ('0x56c8c0', 'dimm_flex2::refreshit'),
        ('0x519320', 'arl_memtime::on_pushButton_clicked'),
        ('0x686aa0', 'nvl_memtime::on_pushButton_clicked'),
        ('0x7f1570', 'dram_tuners::timings'),
    ),
    'r9_d11_ui_affinity': (
        ('0x6d3a00', 'affinity'),
        ('0x6d1f60', 'affinity::affinitywhileloop'),
        ('0x6d28f0', 'affinity::on_start_2_clicked'),
        ('0x6d1050', 'Affinity_Thread2::run'),
        ('0x91f4e0', 'mainwindow2'),
        ('0x91c520', 'mainwindow2::handleTimeout'),
        ('0x930e70', 'mwindow4::show_pos'),
        ('0x939340', 'mwindow5::update_pos'),
        ('0x941c30', 'mwindow6::update_pos'),
        ('0x65fb70', 'mwindow7::update_lines'),
        ('0x502280', 'FontControlWidget::applyFontSize'),
    ),
    'r9_d12_db_bt': (
        ('0x7e3b10', 'diesense::on_pushButton_clicked'),
        ('0x8097f0', 'eff_cal::cal_wprime1024m'),
        ('0x80a240', 'eff_cal::on_pushButton_clicked'),
        ('0x836040', 'hedt_query::get_set_x2999'),
        ('0x834300', 'hedt_query::on_hedt_check_vfs_clicked'),
        ('0x848610', 'intel_client::on_pushButton_clicked'),
        ('0x8f9b40', 'intelvf::get_items2'),
        ('0x8fb220', 'intelvf::get_items'),
        ('0x4fabd0', 'Chat::connectClicked'),
        ('0x4fbd50', 'Chat::send_my_core_monitor'),
        ('0x4fe510', 'ChatClient::startClient'),
        ('0x4ffb20', 'ChatServer::startServer'),
        ('0x501760', 'RemoteSelector2::serviceDiscovered'),
    ),
    'r9_d13_i3c_suite': (
        ('0x907f80', 'MainWindow::on_actionI3C_Master_Slave_triggered'),
        ('0xa01a80', 'true_i3c_master::Apply_clicked'),
        ('0x9ff770', 'true_i3c_master::clear_pending'),
        ('0x9fd4c0', 'true_i3c_master::ibied'),
        ('0x9f6990', 'true_i3c_master::mode_activated'),
        ('0x3b1dd0', 'I3C_MASTER::start_transaction'),
        ('0x3b2640', 'I3C_MASTER::update_hj_role_ibi'),
        ('0x590570', 'i3c_i2c_slave::refresh'),
        ('0x597990', 'i3c_i2c_slave::clear_pending'),
        ('0x3b3f00', 'I3C_SLAVE::initialize'),
        ('0x3b42d0', 'I3C_SLAVE::update_slave_status'),
        ('0x3b4d20', 'MY_UART::open_uart'),
        ('0x9f4140', 'i3c_bus_characteristics::refresh'),
        ('0x9f0e10', 'i3c_slave_characteristics::refresh'),
    ),
    'r9_delta_main_intel': (
        ('0x908150', 'MainWindow::on_actionForce_Sensor_triggered'),
        ('0x90e780', 'MainWindow::on_actionV_Clamp_triggered'),
        ('0x60ff80', 'intel_ctl6::on_dynamic_clicked'),
        ('0x622190', 'intel_ctl6::on_pushButton_clicked'),
        ('0x622e80', 'intel_ctl6::on_pushButton_5_clicked'),
        ('0x61f120', 'intel_ctl6::on_pushButton_8_clicked'),
        ('0x624020', 'intel_ctl6::synch_alle_clicked'),
        ('0x76ef90', 'cpufunctions::on_per_ccx_oc_apply_3_clicked'),
        ('0x76f140', 'cpufunctions::on_per_ccx_oc_apply_4_clicked'),
        ('0x76fa10', 'cpufunctions::on_per_ccx_oc_apply_5_clicked'),
        ('0x770370', 'cpufunctions::on_per_ccx_oc_apply_7_clicked'),
        ('0x76eb80', 'cpufunctions::on_amdhk_start_clicked'),
    ),
    'r9_delta_amd_rw': (
        ('0x6df6e0', 'amd_am3::pm0_monitor'),
        ('0x772ea0', 'cpufunctions::on_pushButton_4_clicked'),
        ('0x7728c0', 'cpufunctions::on_pushButton_7_clicked'),
        ('0x76bdc0', 'cpufunctions::on_Read_button_2_clicked'),
        ('0x77f3b0', 'cpufunctions::on_Read_button_3_clicked'),
        ('0x77dce0', 'cpufunctions::on_Write_button_2_clicked'),
        ('0x77e1a0', 'cpufunctions::on_Write_button_3_clicked'),
        ('0x77e660', 'cpufunctions::on_Write_button_4_clicked'),
        ('0x76caa0', 'cpufunctions::on_Write_button_5_clicked'),
        ('0x770120', 'cpufunctions::on_Write_button_6_clicked'),
        ('0x780310', 'cpufunctions::on_Write_button_7_clicked'),
    ),
    'r9_delta_amd_ui': (
        ('0x76c080', 'cpufunctions::show_me'),
        ('0x76d530', 'cpufunctions::on_apply_1_clicked'),
        ('0x76cd20', 'cpufunctions::on_pushButton_2_clicked'),
        ('0x773670', 'cpufunctions::on_pushButton_3_clicked'),
        ('0x773fe0', 'cpufunctions::on_pushButton_5_clicked'),
        ('0x7856e0', 'cpufunctions::on_pushButton_8_clicked'),
        ('0x7730b0', 'cpufunctions::refresh_bclk'),
        ('0x76ccf0', 'cpufunctions::refresh_i2cports'),
        ('0x76bbf0', 'cpufunctions::refresh_smb_freq'),
        ('0x780b90', 'cpufunctions::refresh_smuio'),
    ),
}

# Default R9 study map strictly tracks the existing 44598dc8 reference ELF.
R9_STUDIES = R9_STUDIES_44598DC8
R9_STUDY_BY_SHA = {
    SOURCE_SHA_44598DC8: R9_STUDIES_44598DC8,
    SOURCE_SHA_75C193B7: R9_STUDIES_75C193B7,
}


def resolve_binary_profile(profile=DEFAULT_BINARY_PROFILE, expected_sha=None):
    """Resolve and cross-check a pinned binary_profile against optional expected_sha."""
    if profile not in BINARY_PROFILES:
        raise ValueError('Unknown binary_profile: ' + str(profile))
    pinned_sha = BINARY_PROFILES[profile]['sha256']
    if expected_sha:
        norm = expected_sha.strip().lower()
        if norm not in R9_STUDY_BY_SHA:
            raise ValueError('Unpinned expected SHA-256: ' + norm)
        if norm != pinned_sha:
            raise ValueError('binary_profile ' + profile + ' disagrees with expected_sha256 ' + norm)
    return pinned_sha


def resolve_r9_procedures(study, expected_sha=SOURCE_SHA_44598DC8):
    """Return the pinned (file_offset, expected_name) tuple for an R9 study."""
    if expected_sha not in R9_STUDY_BY_SHA:
        raise ValueError('Unpinned SHA-256 for R9 REA study: ' + str(expected_sha))
    studies = R9_STUDY_BY_SHA[expected_sha]
    if study not in studies:
        raise ValueError('Unknown R9 REA study: ' + str(study))
    return studies[study]


def _parse_simple_demangle(mangled):
    raw = mangled.split('.', 1)[0]
    if raw.startswith('_ZN'):
        pos = 3
        parts = []
        while pos < len(raw) and raw[pos].isdigit():
            end = pos
            while end < len(raw) and raw[end].isdigit():
                end += 1
            length = int(raw[pos:end])
            parts.append(raw[end:end + length])
            pos = end + length
            if raw[pos:pos + 8] == 'B5cxx11':
                pos += 8
        if pos < len(raw) and raw[pos:pos + 2] in ('C1', 'C2', 'C3'):
            return parts[0] + '::' + parts[0]
        if pos < len(raw) and raw[pos:pos + 2] in ('D0', 'D1', 'D2'):
            return parts[0] + '::~' + parts[0]
        return '::'.join(parts)
    if raw.startswith('_Z') and len(raw) > 2 and raw[2].isdigit():
        end = 2
        while end < len(raw) and raw[end].isdigit():
            end += 1
        length = int(raw[2:end])
        return raw[end:end + length]
    return raw


def verify_elf_tables(elf_bytes):
    """Verify every pinned offset for the matching ELF against PT_LOAD & .symtab."""
    digest = hashlib.sha256(elf_bytes).hexdigest()
    if digest not in R9_STUDY_BY_SHA:
        raise ValueError('ELF SHA-256 is not a pinned R9 reference: ' + digest)
    if elf_bytes[:4] != b'\x7fELF' or elf_bytes[4] != 2 or elf_bytes[5] != 1:
        raise ValueError('Expected ELF64 little-endian binary')
    e_phoff, e_shoff = struct.unpack_from('<QQ', elf_bytes, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum, _ = struct.unpack_from('<HHHHH', elf_bytes, 54)
    exec_loads = []
    for idx in range(e_phnum):
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from(
            '<IIQQQQQQ', elf_bytes, e_phoff + idx * e_phentsize)
        if p_type == 1 and (p_flags & 1):
            exec_loads.append((p_vaddr, p_vaddr + p_filesz, p_offset - p_vaddr))
    sections = [
        struct.unpack_from('<IIQQQQIIQQ', elf_bytes, e_shoff + idx * e_shentsize)
        for idx in range(e_shnum)
    ]
    sym_secs = [sec for sec in sections if sec[1] == 2]
    if not sym_secs:
        raise ValueError('Missing SHT_SYMTAB section')
    sym_sec = sym_secs[0]
    str_off = sections[sym_sec[6]][4]
    by_file_offset = {}
    for pos in range(sym_sec[4], sym_sec[4] + sym_sec[5], sym_sec[9]):
        st_name, st_info, _, _, st_value, st_size = struct.unpack_from('<IBBHQQ', elf_bytes, pos)
        if (st_info & 0xf) == 2 and st_value != 0:
            file_off = None
            for lo, hi, delta in exec_loads:
                if lo <= st_value < hi:
                    file_off = st_value + delta
                    break
            if file_off is None:
                continue
            end = elf_bytes.find(b'\x00', str_off + st_name)
            sym_name = elf_bytes[str_off + st_name:end].decode('utf-8', 'replace')
            by_file_offset.setdefault(file_off, []).append((sym_name, st_size))
    studies = R9_STUDY_BY_SHA[digest]
    counts = {}
    for study, procedures in studies.items():
        seen = set()
        for off_hex, expected_name in procedures:
            off = int(off_hex, 16)
            if off in seen:
                raise ValueError('Duplicate offset in ' + study + ': ' + off_hex)
            seen.add(off)
            syms = by_file_offset.get(off, [])
            if not syms:
                raise ValueError('No STT_FUNC at ' + off_hex + ' in ' + study)
            if elf_bytes[off:off + 5] == b'\xf3\x0f\x1e\xfa\xc3':
                raise ValueError('Empty 5-byte stub at ' + off_hex + ' in ' + study)
            for sym_name, sym_size in syms:
                if sym_size <= 5:
                    raise ValueError('Undersized symbol at ' + off_hex + ': ' + sym_name)
                demangled = _parse_simple_demangle(sym_name)
                if expected_name not in demangled:
                    raise ValueError(
                        'Name mismatch at ' + off_hex + ': expected ' + expected_name + ' in ' + demangled)
        counts[study] = len(procedures)
    return {
        'sha256': digest,
        'studies': len(counts),
        'total_procedures': sum(counts.values()),
        'counts': counts,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--verify-elf', type=Path, required=True,
                        help='Path to pinned ELF binary or zip archive containing it')
    parser.add_argument('--zip-member',
                        help='Member path inside zip archive (e.g. octool-linux/octool)')
    args = parser.parse_args()
    if args.zip_member:
        with zipfile.ZipFile(args.verify_elf) as archive:
            raw = archive.read(args.zip_member)
    else:
        raw = args.verify_elf.read_bytes()
    print(json.dumps(verify_elf_tables(raw), indent=2))


if __name__ == '__main__':
    main()
