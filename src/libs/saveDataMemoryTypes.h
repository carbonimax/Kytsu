// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <cstddef>
#include <type_traits>
namespace Libs::SaveData {
struct SaveDataParam;
inline constexpr size_t SAVE_DATA_MEMORY_MAX_SIZE = 32 * 1024 * 1024;
struct SaveDataIcon {
	void*   buf;
	size_t  buf_size;
	size_t  data_size;
	uint8_t reserved[32];
};

struct SaveDataMemoryData {
	void*   buf;
	size_t  buf_size;
	int64_t offset;
	uint8_t reserved[40];
};

struct SaveDataMemorySet2 {
	int32_t                   user_id;
	uint8_t                   padding[4];
	const SaveDataMemoryData* data;
	const SaveDataParam*      param;
	const SaveDataIcon*       icon;
	uint32_t                  data_num;
	uint32_t                  slot_id;
	uint8_t                   reserved[24];
};

struct SaveDataMemoryGet2 {
	int32_t             user_id;
	uint8_t             padding[4];
	SaveDataMemoryData* data;
	SaveDataParam*      param;
	SaveDataIcon*       icon;
	uint32_t            slot_id;
	uint8_t             reserved[28];
};

struct SaveDataParam {
	char     title[128];
	char     sub_title[128];
	char     detail[1024];
	uint32_t user_param;
	int      pad;
	int64_t  mtime;
	uint8_t  reserved[32];
};
struct SaveDataMemorySetup2 {
	uint32_t             option;
	int32_t              user_id;
	size_t               memory_size;
	size_t               icon_memory_size;
	const SaveDataParam* init_param;
	const SaveDataIcon*  init_icon;
	uint32_t             slot_id;
	uint8_t              reserved[20];
};
struct SaveDataMemorySync {
	int32_t  user_id;
	uint32_t slot_id;
	uint32_t option;
	uint8_t  reserved[28];
};
static_assert(sizeof(SaveDataMemorySync)==40 && offsetof(SaveDataMemorySync,reserved)==12);

struct SaveDataMemorySetupResult {
	size_t  existed_memory_size;
	uint8_t reserved[16];
};
static_assert(sizeof(SaveDataParam)==1328 && sizeof(SaveDataMemorySetup2)==64 && sizeof(SaveDataMemorySetupResult)==24);
static_assert(sizeof(void*)==8 && sizeof(size_t)==8 && sizeof(int)==4);
static_assert(sizeof(SaveDataMemorySet2)==64 && alignof(SaveDataMemorySet2)==8 && offsetof(SaveDataMemorySet2,user_id)==0 && offsetof(SaveDataMemorySet2,data)==8 && offsetof(SaveDataMemorySet2,param)==16 && offsetof(SaveDataMemorySet2,icon)==24 && offsetof(SaveDataMemorySet2,data_num)==32 && offsetof(SaveDataMemorySet2,slot_id)==36 && offsetof(SaveDataMemorySet2,reserved)==40 && std::is_trivially_copyable_v<SaveDataMemorySet2>);
static_assert(sizeof(SaveDataMemoryGet2)==64 && alignof(SaveDataMemoryGet2)==8 && offsetof(SaveDataMemoryGet2,user_id)==0 && offsetof(SaveDataMemoryGet2,data)==8 && offsetof(SaveDataMemoryGet2,param)==16 && offsetof(SaveDataMemoryGet2,icon)==24 && offsetof(SaveDataMemoryGet2,slot_id)==32 && offsetof(SaveDataMemoryGet2,reserved)==36);
static_assert(sizeof(SaveDataMemoryData)==64 && alignof(SaveDataMemoryData)==8 && offsetof(SaveDataMemoryData,buf)==0 && offsetof(SaveDataMemoryData,buf_size)==8 && offsetof(SaveDataMemoryData,offset)==16 && offsetof(SaveDataMemoryData,reserved)==24);
static_assert(sizeof(SaveDataIcon)==56 && alignof(SaveDataIcon)==8 && offsetof(SaveDataIcon,buf)==0 && offsetof(SaveDataIcon,buf_size)==8 && offsetof(SaveDataIcon,data_size)==16 && offsetof(SaveDataIcon,reserved)==24);
static_assert(alignof(SaveDataParam)==8 && offsetof(SaveDataParam,title)==0 && offsetof(SaveDataParam,sub_title)==128 && offsetof(SaveDataParam,detail)==256 && offsetof(SaveDataParam,user_param)==1280 && offsetof(SaveDataParam,pad)==1284 && offsetof(SaveDataParam,mtime)==1288 && offsetof(SaveDataParam,reserved)==1296);
static_assert(std::is_trivially_copyable_v<SaveDataMemoryGet2> && std::is_trivially_copyable_v<SaveDataMemoryData> && std::is_trivially_copyable_v<SaveDataParam> && std::is_trivially_copyable_v<SaveDataIcon>);
struct SceSaveDataDirName {
	char data[32];
};

struct SceSaveDataTitleId {
	char data[10];
	char padding[6];
};

struct SaveDataMountPoint {
	char data[16];
};

struct SaveDataMount3 {
	int                       user_id;
	int                       pad;
	const SceSaveDataDirName* dir_name;
	uint64_t                  blocks;
	uint64_t                  system_blocks;
	uint32_t                  mount_mode;
	int                       pad2;
	int32_t                   resource;
	uint8_t                   reserved[32];
};

struct SaveDataMountResult {
	SaveDataMountPoint mount_point;
	uint64_t           required_blocks;
	uint32_t           unused;
	uint32_t           mount_status;
	uint8_t            reserved[28];
	int                pad;
};

struct SaveDataTransferringMount {
	int32_t                   user_id;
	const SceSaveDataTitleId* title_id;
	const SceSaveDataDirName* dir_name;
	const void*               fingerprint;
	uint8_t                   reserved[32];
};

struct SaveDataPrepareParam {
	int32_t  resource;
	uint32_t prepare_mode;
	uint8_t  reserved[32];
};

struct SaveDataCommitParam {
	int32_t  resource;
	uint32_t commit_mode;
	uint8_t  reserved[32];
};

static_assert(sizeof(SaveDataPrepareParam)==40 && offsetof(SaveDataPrepareParam,reserved)==8);
static_assert(sizeof(SaveDataCommitParam)==40 && offsetof(SaveDataCommitParam,reserved)==8);
static_assert(sizeof(SceSaveDataDirName)==32 && sizeof(SceSaveDataTitleId)==16 && sizeof(SaveDataMountPoint)==16);
static_assert(sizeof(SaveDataTransferringMount)==64 && alignof(SaveDataTransferringMount)==8 && offsetof(SaveDataTransferringMount,user_id)==0 && offsetof(SaveDataTransferringMount,title_id)==8 && offsetof(SaveDataTransferringMount,dir_name)==16 && offsetof(SaveDataTransferringMount,fingerprint)==24 && offsetof(SaveDataTransferringMount,reserved)==32);
static_assert(sizeof(SaveDataMount3)==80 && alignof(SaveDataMount3)==8 && offsetof(SaveDataMount3,dir_name)==8 && offsetof(SaveDataMount3,blocks)==16 && offsetof(SaveDataMount3,system_blocks)==24 && offsetof(SaveDataMount3,mount_mode)==32 && offsetof(SaveDataMount3,resource)==40 && offsetof(SaveDataMount3,reserved)==44);
static_assert(sizeof(SaveDataMountResult)==64 && alignof(SaveDataMountResult)==8 && offsetof(SaveDataMountResult,mount_point)==0 && offsetof(SaveDataMountResult,required_blocks)==16 && offsetof(SaveDataMountResult,unused)==24 && offsetof(SaveDataMountResult,mount_status)==28 && offsetof(SaveDataMountResult,reserved)==32 && offsetof(SaveDataMountResult,pad)==60);
static_assert(std::is_trivially_copyable_v<SaveDataTransferringMount> && std::is_trivially_copyable_v<SaveDataMountResult>);

// The name, details and date the save data dialog shows for a save. The title ID may be null for
// the running title. False when the save does not exist or its metadata cannot be read.
bool SaveDataGetDisplayParam(int32_t user_id, const SceSaveDataTitleId* title_id,
                             const SceSaveDataDirName& dir_name, SaveDataParam* param);

#if defined(KYTY_FEX_GUEST)
int SaveDataMount3Private(const SaveDataMount3* mount, SaveDataMountResult* result, const char** refusal, uint64_t* generation);
void SaveDataCancelMountPrivate(const SaveDataMountPoint& point, uint64_t generation);
int SaveDataSetParamPrivate(const SaveDataMountPoint* point, uint32_t type, const void* data, size_t size, const char** refusal);
#endif

}
