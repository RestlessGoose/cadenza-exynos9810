enum acpm_dvfs_id {
	dvfs_mif = ACPM_VCLK_TYPE,
	dvfs_int,
	dvfs_cpucl0,
	dvfs_cpucl1,
	dvfs_g3d,
	dvfs_intcam,
	dvfs_cam,
	dvfs_disp,
	dvs_g3dm,
	dvs_cp,
};

struct vclk acpm_vclk_list[] = {
	CMUCAL_ACPM_VCLK(dvfs_mif, MARGIN_MIF),
	CMUCAL_ACPM_VCLK(dvfs_int, MARGIN_INT),
	CMUCAL_ACPM_VCLK(dvfs_cpucl0, MARGIN_BIG),
	CMUCAL_ACPM_VCLK(dvfs_cpucl1, MARGIN_LIT),
	CMUCAL_ACPM_VCLK(dvfs_g3d, MARGIN_G3D),
	CMUCAL_ACPM_VCLK(dvfs_intcam, MARGIN_INTCAM),
	CMUCAL_ACPM_VCLK(dvfs_cam, MARGIN_CAM),
	CMUCAL_ACPM_VCLK(dvfs_disp, MARGIN_DISP),
	CMUCAL_ACPM_VCLK(dvs_g3dm, MARGIN_G3DM),
	CMUCAL_ACPM_VCLK(dvs_cp, MARGIN_CP),
};

unsigned int acpm_vclk_size = 10;
