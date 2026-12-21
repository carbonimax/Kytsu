// All callbacks admitted here store or silently ignore CPU register state. Validate the whole table before any callback.
const char* GuestRegisterPairReason(uint32_t opcode,uint32_t raw,uint32_t value) noexcept {
 if (raw==UINT32_MAX) return "SENTINEL";
 const auto r=raw&~0x70000000u;
 const auto range=[&](uint32_t first,uint32_t last,uint32_t stride=1) { return r>=first && r<=last && (r-first)%stride==0; };
 if (opcode==Pm4::IT_SET_SH_REG_INDIRECT) {
  if (r>=Pm4::SH_NUM) return "OFFSET_OR_SELECTOR";
  switch (r) {
   case Pm4::SPI_GRAPHICS_SHADER_CONTROL_HS: case Pm4::SPI_GRAPHICS_SHADER_CONTROL_GS: case Pm4::SPI_GRAPHICS_SHADER_CONTROL_PS:
   case Pm4::SPI_SHADER_PGM_LO_GS: case Pm4::SPI_SHADER_PGM_HI_GS:
   case Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS: case Pm4::SPI_SHADER_USER_DATA_ADDR_HI_GS:
   case Pm4::SPI_SHADER_PGM_LO_ES: case Pm4::SPI_SHADER_PGM_HI_ES: case Pm4::SPI_SHADER_PACE_ID_GS: case Pm4::SPI_SHADER_PGM_RSRC1_GS: case Pm4::SPI_SHADER_PGM_RSRC2_GS:
   case Pm4::SPI_SHADER_PGM_LO_PS: case Pm4::SPI_SHADER_PGM_HI_PS: case Pm4::SPI_SHADER_PACE_ID_PS: case Pm4::SPI_SHADER_PGM_RSRC1_PS: case Pm4::SPI_SHADER_PGM_RSRC2_PS:
   case Pm4::COMPUTE_PGM_LO: case Pm4::COMPUTE_PGM_HI: case Pm4::COMPUTE_PGM_RSRC1: case Pm4::COMPUTE_PGM_RSRC2: case Pm4::COMPUTE_PGM_RSRC3:
   case Pm4::COMPUTE_NUM_THREAD_X: case Pm4::COMPUTE_NUM_THREAD_Y: case Pm4::COMPUTE_NUM_THREAD_Z: case Pm4::COMPUTE_PACE_ID: case Pm4::COMPUTE_RESOURCE_LIMITS:
   case Pm4::SPI_SHADER_PGM_CHKSUM_HS: case Pm4::SPI_SHADER_PGM_RSRC1_HS: case Pm4::SPI_SHADER_PGM_RSRC2_HS: case Pm4::SPI_SHADER_PGM_RSRC4_GS: case Pm4::SPI_SHADER_PGM_RSRC4_HS:
    return g_hw_sh_indirect_func[r] ? nullptr : "SETTER_UNAVAILABLE";
   // The native callback ignores the toolkit's redundant GS-front allocation metadata.
   case 0x0ca: return g_hw_sh_indirect_func[r] ? nullptr : "SETTER_UNAVAILABLE";
   // The setter ignores the dispatch start, which is only correct when it is zero.
   case Pm4::COMPUTE_START_X: case Pm4::COMPUTE_START_Y: case Pm4::COMPUTE_START_Z: return value ? "COMPUTE_START_NONZERO" : g_hw_sh_indirect_func[r] ? nullptr : "SETTER_UNAVAILABLE";
   default: return "NOT_OBSERVED_SHADER_CONTROL";
  }
 }
 if (opcode==Pm4::IT_SET_UCONFIG_REG_INDIRECT) {
  if (r>=Pm4::UC_NUM) return "OFFSET_OR_SELECTOR";
  bool allowed=range(Pm4::FSR_CONTROL_POINTS_LEFT_X,Pm4::FSR_CONTROL_POINTS_LEFT_X+3) || range(Pm4::FSR_CONTROL_POINTS_LEFT_Y,Pm4::FSR_CONTROL_POINTS_LEFT_Y+3) || range(Pm4::FSR_ALPHA_LEFT_X,Pm4::FSR_ALPHA_LEFT_X+1) || range(Pm4::FSR_ALPHA_LEFT_Y,Pm4::FSR_ALPHA_LEFT_Y+1) || range(Pm4::FSR_WINDOW_LEFT,Pm4::FSR_WINDOW_LEFT+1);
  switch(r) {
   case Pm4::VGT_PRIMITIVE_TYPE: if (value&~(Pm4::VGT_PRIMITIVE_TYPE_PRIM_TYPE_MASK<<Pm4::VGT_PRIMITIVE_TYPE_PRIM_TYPE_SHIFT)) return "PRIMITIVE_BITS"; allowed=true; break;
   case Pm4::VGT_INDEX_TYPE: if (value>2) return "INDEX_TYPE"; allowed=true; break;
   case Pm4::GE_CNTL: if (value&~((Pm4::GE_CNTL_PRIM_GRP_SIZE_MASK<<Pm4::GE_CNTL_PRIM_GRP_SIZE_SHIFT)|(Pm4::GE_CNTL_VERT_GRP_SIZE_MASK<<Pm4::GE_CNTL_VERT_GRP_SIZE_SHIFT))) return "GE_CONTROL_BITS"; allowed=true; break;
   case Pm4::GE_USER_VGPR_EN: if (value&~((Pm4::GE_USER_VGPR_EN_EN_USER_VGPR1_MASK<<Pm4::GE_USER_VGPR_EN_EN_USER_VGPR1_SHIFT)|(Pm4::GE_USER_VGPR_EN_EN_USER_VGPR2_MASK<<Pm4::GE_USER_VGPR_EN_EN_USER_VGPR2_SHIFT)|(Pm4::GE_USER_VGPR_EN_EN_USER_VGPR3_MASK<<Pm4::GE_USER_VGPR_EN_EN_USER_VGPR3_SHIFT))) return "USER_VGPR_BITS"; allowed=true; break;
   case Pm4::GE_STEREO_CNTL: if (value&~(Pm4::GE_STEREO_CNTL_RT_SLICE_MASK|Pm4::GE_STEREO_CNTL_VIEWPORT_MASK)) return "STEREO_ENABLE_OR_RESERVED"; allowed=true; break;
   case Pm4::GDS_OA_CNTL: if (value>=HW::GdsOaState::COUNTERS_NUM) return "GDS_INDEX_BITS"; allowed=true; break;
   case Pm4::GDS_OA_ADDRESS: if (value&~0xc0f3ffffu) return "GDS_ADDRESS_BITS"; allowed=true; break;
   case Pm4::VGT_OBJECT_ID: case Pm4::GE_INDX_OFFSET: case Pm4::GE_MULTI_PRIM_IB_RESET_EN: case Pm4::GDS_OA_COUNTER: allowed=true; break;
   case Pm4::IA_MULTI_VGT_PARAM: case Pm4::TA_CS_BC_BASE_ADDR: case Pm4::TA_CS_BC_BASE_ADDR_HI: case Pm4::TEXTURE_GRADIENT_FACTORS: case Pm4::TEXTURE_GRADIENT_CONTROL: case Pm4::UC_PARAMETER_OVERSUBSCRIPTION: allowed=true; break;
  }
  return allowed ? (g_hw_uc_indirect_func[r] ? nullptr : "SETTER_UNAVAILABLE") : "NOT_CPU_UCONFIG";
 }
 if (opcode!=Pm4::IT_SET_CONTEXT_REG_INDIRECT || r>=Pm4::CX_NUM) return "OFFSET_OR_SELECTOR";
 bool allowed=r==Pm4::CX_NOP;
 const std::array<std::array<uint32_t,3>,27> ranges{{
  {Pm4::CB_COLOR0_BASE,Pm4::CB_COLOR7_BASE,15},{Pm4::CB_COLOR0_BASE_EXT,Pm4::CB_COLOR7_BASE_EXT,1},{Pm4::CB_COLOR0_VIEW,Pm4::CB_COLOR7_VIEW,15},
  {Pm4::CB_COLOR0_INFO,Pm4::CB_COLOR7_INFO,15},{Pm4::CB_COLOR0_ATTRIB,Pm4::CB_COLOR7_ATTRIB,15},{Pm4::CB_COLOR0_ATTRIB2,Pm4::CB_COLOR7_ATTRIB2,1},{Pm4::CB_COLOR0_ATTRIB3,Pm4::CB_COLOR7_ATTRIB3,1},
  {Pm4::CB_COLOR0_DCC_CONTROL,Pm4::CB_COLOR7_DCC_CONTROL,15},{Pm4::CB_COLOR0_CMASK,Pm4::CB_COLOR7_CMASK,15},{Pm4::CB_COLOR0_CMASK_BASE_EXT,Pm4::CB_COLOR7_CMASK_BASE_EXT,1},
  {Pm4::CB_COLOR0_FMASK,Pm4::CB_COLOR7_FMASK,15},{Pm4::CB_COLOR0_FMASK_BASE_EXT,Pm4::CB_COLOR7_FMASK_BASE_EXT,1},{Pm4::CB_COLOR0_DCC_BASE,Pm4::CB_COLOR7_DCC_BASE,15},{Pm4::CB_COLOR0_DCC_BASE_EXT,Pm4::CB_COLOR7_DCC_BASE_EXT,1},
  {Pm4::CB_COLOR0_CLEAR_WORD0,Pm4::CB_COLOR7_CLEAR_WORD0,15},{Pm4::CB_COLOR0_CLEAR_WORD1,Pm4::CB_COLOR7_CLEAR_WORD1,15},{Pm4::PA_CL_VPORT_XSCALE,Pm4::PA_CL_VPORT_XSCALE_15,6},{Pm4::PA_CL_VPORT_XOFFSET,Pm4::PA_CL_VPORT_XOFFSET_15,6},
  {Pm4::PA_CL_VPORT_YSCALE,Pm4::PA_CL_VPORT_YSCALE_15,6},{Pm4::PA_CL_VPORT_YOFFSET,Pm4::PA_CL_VPORT_YOFFSET_15,6},{Pm4::PA_CL_VPORT_ZSCALE,Pm4::PA_CL_VPORT_ZSCALE_15,6},{Pm4::PA_CL_VPORT_ZOFFSET,Pm4::PA_CL_VPORT_ZOFFSET_15,6},
  {Pm4::SPI_PS_INPUT_CNTL_0,Pm4::SPI_PS_INPUT_CNTL_31,1},{Pm4::PA_SC_VPORT_SCISSOR_0_TL,Pm4::PA_SC_VPORT_SCISSOR_15_TL,2},{Pm4::PA_SC_VPORT_SCISSOR_0_BR,Pm4::PA_SC_VPORT_SCISSOR_15_BR,2},{Pm4::PA_SC_VPORT_ZMIN_0,Pm4::PA_SC_VPORT_ZMIN_15,2},{Pm4::PA_SC_VPORT_ZMAX_0,Pm4::PA_SC_VPORT_ZMAX_15,2}}};
 for (const auto& a:ranges) allowed|=range(a[0],a[1],a[2]);
 allowed|=range(Pm4::PA_CL_GB_VERT_CLIP_ADJ,Pm4::PA_CL_GB_HORZ_DISC_ADJ) || range(Pm4::CB_BLEND_RED,Pm4::CB_BLEND_ALPHA) || range(Pm4::CB_BLEND0_CONTROL,Pm4::CB_BLEND0_CONTROL+7) || range(Pm4::PA_SC_CLIPRECT_RULE,Pm4::PA_SC_CLIPRECT_0_TL+7) || range(Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0,Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0+15) || range(Pm4::PA_CL_UCP_0_X,Pm4::PA_CL_UCP_5_W) || range(Pm4::DB_SRESULTS_COMPARE_STATE0,Pm4::DB_SRESULTS_COMPARE_STATE1);
 switch(r) {
  case Pm4::PA_SU_VTX_CNTL: case Pm4::DB_ALPHA_TO_MASK: case Pm4::SPI_VS_OUT_CONFIG: case Pm4::SPI_SHADER_POS_FORMAT: case Pm4::SPI_SHADER_IDX_FORMAT: case Pm4::PA_CL_VS_OUT_CNTL:
  case Pm4::GE_NGG_SUBGRP_CNTL: case Pm4::VGT_GS_INSTANCE_CNT: case Pm4::VGT_GS_ONCHIP_CNTL: case Pm4::VGT_HOS_MAX_TESS_LEVEL: case Pm4::VGT_HOS_MIN_TESS_LEVEL: case Pm4::GE_MAX_OUTPUT_PER_SUBGROUP:
  case Pm4::VGT_ESGS_RING_ITEMSIZE: case Pm4::VGT_GS_MAX_VERT_OUT: case Pm4::VGT_PRIMITIVEID_EN: case Pm4::VGT_REUSE_OFF: case Pm4::VGT_MULTI_PRIM_IB_RESET_INDX: case Pm4::VGT_TESS_DISTRIBUTION: case Pm4::VGT_SHADER_STAGES_EN: case Pm4::VGT_LS_HS_CONFIG: case Pm4::VGT_GS_OUT_PRIM_TYPE: case Pm4::VGT_TF_PARAM:
  case Pm4::SPI_SHADER_Z_FORMAT: case Pm4::SPI_SHADER_COL_FORMAT: case Pm4::SPI_PS_INPUT_ENA: case Pm4::SPI_PS_INPUT_ADDR: case Pm4::SPI_PS_IN_CONTROL: case Pm4::SPI_BARYC_CNTL: case Pm4::DB_SHADER_CONTROL: case Pm4::CB_SHADER_MASK: case Pm4::PA_SC_SHADER_CONTROL: case Pm4::CB_TARGET_MASK:
  case Pm4::PA_SC_SCREEN_SCISSOR_TL: case Pm4::PA_SC_SCREEN_SCISSOR_BR: case Pm4::PA_SC_GENERIC_SCISSOR_TL: case Pm4::PA_SC_GENERIC_SCISSOR_BR: case Pm4::PA_SU_HARDWARE_SCREEN_OFFSET: case Pm4::PA_SC_WINDOW_OFFSET: case Pm4::PA_SC_WINDOW_SCISSOR_TL: case Pm4::PA_SC_WINDOW_SCISSOR_BR:
  case Pm4::PA_SU_SC_MODE_CNTL: case Pm4::PA_SU_POLY_OFFSET_DB_FMT_CNTL: case Pm4::PA_SU_POLY_OFFSET_CLAMP: case Pm4::PA_SU_POLY_OFFSET_FRONT_SCALE: case Pm4::PA_SU_POLY_OFFSET_FRONT_OFFSET: case Pm4::PA_SU_POLY_OFFSET_BACK_SCALE: case Pm4::PA_SU_POLY_OFFSET_BACK_OFFSET:
  case Pm4::DB_Z_INFO: case Pm4::DB_DEPTH_BOUNDS_MIN: case Pm4::DB_DEPTH_BOUNDS_MAX: case Pm4::DB_STENCIL_INFO: case Pm4::DB_Z_READ_BASE: case Pm4::DB_Z_READ_BASE_HI: case Pm4::DB_STENCIL_READ_BASE: case Pm4::DB_STENCIL_READ_BASE_HI: case Pm4::DB_Z_WRITE_BASE: case Pm4::DB_Z_WRITE_BASE_HI: case Pm4::DB_STENCIL_WRITE_BASE: case Pm4::DB_STENCIL_WRITE_BASE_HI: case Pm4::DB_HTILE_DATA_BASE: case Pm4::DB_HTILE_DATA_BASE_HI: case Pm4::DB_SHADING_RATE_ENCODING:
  case Pm4::DB_DEPTH_VIEW: case Pm4::DB_DEPTH_SIZE_XY: case Pm4::DB_DEPTH_CLEAR: case Pm4::DB_STENCIL_CLEAR: case Pm4::DB_STENCIL_CONTROL: case Pm4::DB_RENDER_CONTROL: case Pm4::DB_RENDER_OVERRIDE: case Pm4::DB_STENCILREFMASK: case Pm4::DB_STENCILREFMASK_BF: case Pm4::PA_CL_CLIP_CNTL: case Pm4::PA_SU_LINE_CNTL: case Pm4::PA_CL_VTE_CNTL: case Pm4::PA_SC_MODE_CNTL_0: case Pm4::PA_SC_AA_CONFIG: case Pm4::PA_SC_CENTROID_PRIORITY_0: case Pm4::PA_SC_CENTROID_PRIORITY_1: case Pm4::CB_COLOR_CONTROL: case Pm4::DB_DEPTH_CONTROL: case Pm4::DB_EQAA: allowed=true; break;
  case Pm4::CB_DCC_CONTROL: case Pm4::CB_RMI_GL2_CACHE_CONTROL: case Pm4::DB_COUNT_CONTROL: case Pm4::DB_DFSM_CONTROL: case Pm4::DB_RENDER_OVERRIDE2: case Pm4::DB_RMI_L2_CACHE_CONTROL: case Pm4::FSR_RECURSIONS0: case Pm4::FSR_RECURSIONS1: case Pm4::PA_CL_OBJPRIM_ID_CNTL:
  case Pm4::PA_SC_BINNER_CNTL_0: case Pm4::PA_SC_BINNER_CNTL_1: case Pm4::PA_SC_CONSERVATIVE_RASTERIZATION_CNTL: case Pm4::PA_SC_FOV_WINDOW_LR: case Pm4::PA_SC_FOV_WINDOW_TB: case Pm4::PA_SC_FSR_ENABLE: case Pm4::PA_SC_MODE_CNTL_1:
  case Pm4::PA_SU_POINT_MINMAX: case Pm4::PA_SU_POINT_SIZE: case Pm4::TA_BC_BASE_ADDR: case Pm4::TA_BC_BASE_ADDR_HI: case Pm4::VGT_DRAW_PAYLOAD_CNTL: case Pm4::VGT_PRIMITIVEID_RESET: allowed=true; break;
  // Sample masks are ignored by the setters, so only the neutral values are correct.
  case Pm4::PA_SC_AA_MASK_X0Y0_X1Y0: case Pm4::PA_SC_AA_MASK_X0Y1_X1Y1: if (value!=UINT32_MAX) return "AA_MASK_ACTIVE"; allowed=true; break;
  case Pm4::PS_SHADER_SAMPLE_EXCLUSION_MASK: if (value) return "SAMPLE_EXCLUSION_ACTIVE"; allowed=true; break;
 }
 if (!allowed) return "NOT_CPU_CONTEXT";
 if (range(Pm4::CB_COLOR0_DCC_CONTROL,Pm4::CB_COLOR7_DCC_CONTROL,15) && KYTY_PM4_GET(value,CB_COLOR0_DCC_CONTROL,INDEPENDENT_64B_BLOCKS) && KYTY_PM4_GET(value,CB_COLOR0_DCC_CONTROL,INDEPENDENT_128B_BLOCKS)) return "DCC_BLOCK_SIZE";
 if (range(Pm4::CB_COLOR0_ATTRIB3,Pm4::CB_COLOR7_ATTRIB3) && bool(KYTY_PM4_GET(value,CB_COLOR0_ATTRIB3,CMASK_PIPE_ALIGNED))!=bool(KYTY_PM4_GET(value,CB_COLOR0_ATTRIB3,DCC_PIPE_ALIGNED))) return "ATTRIB3_ALIGNMENT";
 if (r==Pm4::DB_SHADING_RATE_ENCODING && KYTY_PM4_GET(value,DB_SHADING_RATE_ENCODING,SHADING_RATE_ENCODING)>2) return "SHADING_RATE_ENCODING";
 return r==Pm4::CX_NOP || g_hw_ctx_indirect_func[r] ? nullptr : "SETTER_UNAVAILABLE";
}
const char* PrepareGuestRegisterPairs(uint32_t opcode,std::span<const uint32_t> pairs,std::vector<GuestRegisterWrite>& out,size_t& first_refusal) {
 first_refusal=0;
 if (pairs.empty() || pairs.size()%2 || pairs.size()/2>0x3fff) return "TABLE_SIZE";
 std::vector<GuestRegisterWrite> prepared;
 prepared.reserve(pairs.size()/2);
 for (size_t i=0;i<pairs.size();i+=2) {
  first_refusal=i/2;
  if (const auto* why=GuestRegisterPairReason(opcode,pairs[i],pairs[i+1])) return why;
  const auto r=pairs[i]&~0x70000000u;
  const auto fn=opcode==Pm4::IT_SET_SH_REG_INDIRECT ? g_hw_sh_indirect_func[r] : opcode==Pm4::IT_SET_UCONFIG_REG_INDIRECT ? g_hw_uc_indirect_func[r] : g_hw_ctx_indirect_func[r];
  if (fn) prepared.push_back({r,pairs[i+1],fn});
 }
 first_refusal=pairs.size()/2; out=std::move(prepared); return nullptr;
}
// Starts of the former packet-specific parsers. Keep the biased path's original
// admission for multi-value packets after main moved to per-register callbacks.
static bool GuestDirectParserStart(uint32_t offset,bool context) noexcept {
 if (!context) {
  switch (offset) {
  case Pm4::VGT_PRIMITIVE_TYPE: case Pm4::VGT_INDEX_TYPE: case Pm4::VGT_OBJECT_ID:
  case Pm4::TEXTURE_GRADIENT_FACTORS: case Pm4::TEXTURE_GRADIENT_CONTROL: case Pm4::IA_MULTI_VGT_PARAM:
  case Pm4::GE_MULTI_PRIM_IB_RESET_EN: case Pm4::TA_CS_BC_BASE_ADDR: case Pm4::TA_CS_BC_BASE_ADDR_HI:
  case Pm4::GE_INDX_OFFSET: case Pm4::GDS_OA_CNTL: case Pm4::GDS_OA_COUNTER:
  case Pm4::GDS_OA_ADDRESS:
   return true;
   default: return false;
  }
 }
 switch (offset) {
  case Pm4::DB_RENDER_CONTROL: case Pm4::DB_COUNT_CONTROL: case Pm4::DB_RENDER_OVERRIDE:
  case Pm4::DB_RENDER_OVERRIDE2: case Pm4::DB_DFSM_CONTROL: case Pm4::DB_RMI_L2_CACHE_CONTROL:
  case Pm4::CB_RMI_GL2_CACHE_CONTROL: case Pm4::TA_BC_BASE_ADDR: case Pm4::TA_BC_BASE_ADDR_HI:
  case Pm4::DB_STENCIL_CLEAR: case Pm4::DB_DEPTH_CLEAR: case Pm4::PA_SC_SCREEN_SCISSOR_TL:
  case Pm4::DB_STENCIL_INFO: case Pm4::PA_SU_HARDWARE_SCREEN_OFFSET: case Pm4::PA_SC_WINDOW_OFFSET:
  case Pm4::PA_SC_WINDOW_SCISSOR_TL: case Pm4::CB_TARGET_MASK: case Pm4::PA_SC_GENERIC_SCISSOR_TL:
  case Pm4::CB_DCC_CONTROL: case Pm4::DB_STENCIL_CONTROL: case Pm4::DB_STENCILREFMASK:
  case Pm4::SPI_PS_INPUT_CNTL_0: case Pm4::SPI_TMPRING_SIZE: case Pm4::DB_DEPTH_CONTROL:
  case Pm4::DB_EQAA: case Pm4::CB_COLOR_CONTROL: case Pm4::DB_DEPTH_BOUNDS_MIN:
  case Pm4::DB_DEPTH_BOUNDS_MAX: case Pm4::PA_SU_POINT_SIZE: case Pm4::PA_SU_POINT_MINMAX:
  case Pm4::PA_CL_CLIP_CNTL: case Pm4::PA_SU_SC_MODE_CNTL: case Pm4::PA_SU_POLY_OFFSET_DB_FMT_CNTL:
  case Pm4::PA_SU_POLY_OFFSET_CLAMP: case Pm4::PA_SU_POLY_OFFSET_FRONT_SCALE: case Pm4::PA_SU_POLY_OFFSET_FRONT_OFFSET:
  case Pm4::PA_SU_POLY_OFFSET_BACK_SCALE: case Pm4::PA_SU_POLY_OFFSET_BACK_OFFSET: case Pm4::PA_CL_VTE_CNTL:
  case Pm4::PA_SU_LINE_CNTL: case Pm4::PA_SC_FOV_WINDOW_LR: case Pm4::PA_SC_FOV_WINDOW_TB:
  case Pm4::PA_SC_MODE_CNTL_0: case Pm4::PA_SC_MODE_CNTL_1: case Pm4::PA_SC_AA_CONFIG:
  case Pm4::PA_SC_CENTROID_PRIORITY_0: case Pm4::PA_SC_CENTROID_PRIORITY_1: case Pm4::PA_SC_AA_MASK_X0Y0_X1Y0:
  case Pm4::PA_SC_AA_MASK_X0Y1_X1Y1: case Pm4::PA_SU_VTX_CNTL: case Pm4::PS_SHADER_SAMPLE_EXCLUSION_MASK:
  case Pm4::PA_SC_BINNER_CNTL_0: case Pm4::PA_SC_BINNER_CNTL_1: case Pm4::PA_SC_CONSERVATIVE_RASTERIZATION_CNTL:
  case Pm4::VGT_DRAW_PAYLOAD_CNTL: case Pm4::VGT_PRIMITIVEID_RESET: case Pm4::PA_CL_OBJPRIM_ID_CNTL:
  case Pm4::VGT_SHADER_STAGES_EN:
   return true;
   default: break;
 }
 const auto within=[&](uint32_t start,uint32_t count) { return offset>=start && offset-start<count; };
 return (offset>=Pm4::CB_COLOR0_INFO && offset<=Pm4::CB_COLOR7_INFO && (offset-Pm4::CB_COLOR0_INFO)%15u==0) ||
        within(Pm4::CB_BLEND0_CONTROL,8) || within(Pm4::PA_SC_CLIPRECT_RULE,Pm4::PA_SC_CLIPRECT_0_TL+8-Pm4::PA_SC_CLIPRECT_RULE) ||
        within(Pm4::PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0,16) || within(Pm4::PA_SC_VPORT_SCISSOR_0_TL,32) ||
        within(Pm4::PA_SC_VPORT_ZMIN_0,32) || within(Pm4::PA_CL_VPORT_XSCALE,96);
}

// Direct SET_CONTEXT_REG / SET_UCONFIG_REG(_INDEX) become (offset+i,value) pairs for the indirect admission and setters, bypassing the unaudited direct parsers.
const char* PrepareGuestDirectRegisters(std::span<const uint32_t> p,std::vector<GuestRegisterWrite>& out,size_t& first_refusal) {
 first_refusal=0;
 if (p.size()<3 || (p[0]>>30)!=3 || (p[0]&0xffu) || KYTY_PM4_LEN(p[0])!=p.size()) return "PACKET_SHAPE";
 const auto op=(p[0]>>8)&0xffu;
 if (op!=Pm4::IT_SET_CONTEXT_REG && op!=Pm4::IT_SET_UCONFIG_REG && op!=Pm4::IT_SET_UCONFIG_REG_INDEX) return "PACKET_SHAPE";
 const uint32_t first=op==Pm4::IT_SET_UCONFIG_REG_INDEX ? p[1]&0x0fffffffu : NormalizeRegisterOffset(p[1]);
 const bool cx=op==Pm4::IT_SET_CONTEXT_REG;
 // CpOpSetUconfigReg skips a whole UC_NOP packet, whatever its length.
 if (!cx && first==Pm4::UC_NOP) { out.clear(); return nullptr; }
 // A dedicated direct parser decides how many values it consumes; pairs match it only for a single value (indirect semantics), so runs need the parser-free fallback.
 if (p.size()>3 && (first >= (cx ? Pm4::CX_NUM : Pm4::UC_NUM) || GuestDirectParserStart(first,cx))) return "PARSER_RUN";
 std::vector<uint32_t> pairs;
 pairs.reserve((p.size()-2)*2);
 for (size_t i=2;i<p.size();i++) { pairs.push_back(first+uint32_t(i-2)); pairs.push_back(p[i]); }
 return PrepareGuestRegisterPairs(cx ? Pm4::IT_SET_CONTEXT_REG_INDIRECT : Pm4::IT_SET_UCONFIG_REG_INDIRECT,pairs,out,first_refusal);
}
