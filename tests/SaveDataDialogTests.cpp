#include "libs/dialog.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace Loader::Timer {
double GetTimeMs() {
	return 0.0;
}
} // namespace Loader::Timer

namespace {
namespace Save = Libs::Dialog::SaveDataDialog;

struct BaseParam {
	uint64_t size;
	uint8_t  reserved[36];
	uint32_t magic;
};

struct Items {
	int32_t     user_id;
	uint32_t    pad0;
	const void* title_id;
	const void* dir_names;
	uint32_t    dir_names_num;
	uint32_t    pad1;
	const void* new_item;
	int32_t     focus_pos;
	uint32_t    pad2;
	const void* focus_dir_name;
	int32_t     item_style;
	uint8_t     reserved[36];
};

struct UserMessage {
	int32_t     button_type;
	int32_t     message_type;
	const char* message;
	uint8_t     reserved[32];
};

struct Param {
	BaseParam    base;
	int32_t      size;
	int32_t      mode;
	int32_t      display_type;
	uint32_t     pad0;
	void*        animation;
	Items*       items;
	UserMessage* user_message;
	void*        system_message;
	void*        error_code;
	void*        progress_bar;
	void*        user_data;
	void*        option;
	void*        wizard;
	uint8_t      reserved[16];
};

static_assert(sizeof(BaseParam) == 48);
static_assert(sizeof(Items) == 96);
static_assert(sizeof(Param) == 152);
static_assert(offsetof(Param, items) == 72);
static_assert(offsetof(Param, user_data) == 112);

bool CheckLatestStatus(const char* stage) {
	const int updated = Save::SaveDataDialogUpdateStatus();
	const int current = Save::SaveDataDialogGetStatus();
	if (updated != current) {
		std::fprintf(stderr,
		             "SaveDataDialogTests: %s: UpdateStatus returned %d but the current "
		             "status is %d\n",
		             stage, updated, current);
		return false;
	}
	return true;
}

bool CheckStatus(int actual, int expected, const char* stage) {
	if (actual != expected) {
		std::fprintf(stderr, "SaveDataDialogTests: %s: expected %d, got %d\n", stage, expected,
		             actual);
		return false;
	}
	return true;
}

bool TestRunningThenFinished(Param& param) {
	bool passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, "Open");
	for (int poll = 0; poll < 3; ++poll) {
		passed =
		    CheckStatus(Save::SaveDataDialogGetStatus(), 2, "peek before first update") && passed;
	}
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 2, "first update") && passed;
	for (int poll = 0; poll < 3; ++poll) {
		passed =
		    CheckStatus(Save::SaveDataDialogGetStatus(), 2, "peek after first update") && passed;
	}
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 3, "second update") && passed;
	passed = CheckStatus(Save::SaveDataDialogGetStatus(), 3, "finished peek") && passed;
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 3, "finished update") && passed;
	return passed;
}

bool TestCloseAndReset(Param& param) {
	bool passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, "Open before Close");
	passed =
	    CheckStatus(Save::SaveDataDialogClose(nullptr), 0, "Close before first poll") && passed;
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 3, "poll after Close") && passed;
	passed = CheckStatus(Save::SaveDataDialogGetStatus(), 3, "peek after Close") && passed;
	passed = TestRunningThenFinished(param) && passed;

	passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, "Open before Terminate") && passed;
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 2, "poll before Terminate") && passed;
	passed = CheckStatus(Save::SaveDataDialogTerminate(), 0, "Terminate while running") && passed;
	passed = CheckStatus(Save::SaveDataDialogGetStatus(), 0, "peek after Terminate") && passed;
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 0, "poll after Terminate") && passed;
	passed = CheckStatus(Save::SaveDataDialogInitialize(), 0, "reinitialize") && passed;
	passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 1, "initialized update") && passed;
	passed = TestRunningThenFinished(param) && passed;
	return passed;
}

struct MsgUserMessage {
	int32_t     button_type;
	uint32_t    pad;
	const char* msg;
	void*       buttons_param;
	uint8_t     reserved[24];
};

struct MsgParam {
	BaseParam       base;
	uint64_t        size;
	int32_t         mode;
	uint32_t        pad0;
	MsgUserMessage* user_msg_param;
	void*           prog_bar_param;
	void*           sys_msg_param;
	int32_t         user_id;
	uint8_t         reserved[40];
	uint32_t        pad1;
};

static_assert(offsetof(MsgParam, mode) == 0x38);
static_assert(offsetof(MsgParam, user_msg_param) == 0x40);
static_assert(offsetof(MsgUserMessage, msg) == 8);

bool CheckText(const MsgParam& param, const char* expected, const char* stage) {
	const auto text = Libs::Dialog::MsgDialog::UserMessageText(&param);
	if (text != expected) {
		std::fprintf(stderr, "SaveDataDialogTests: %s: expected \"%s\", got \"%s\"\n", stage,
		             expected, text.c_str());
		return false;
	}
	return true;
}

bool TestMsgDialogUserText() {
	constexpr int32_t mode_user_msg     = 1;
	constexpr int32_t mode_progress_bar = 2;
	MsgUserMessage    user {};
	user.msg = "Unable to launch: missing base entitlement.";
	MsgParam param {};
	param.size           = sizeof(MsgParam);
	param.mode           = mode_user_msg;
	param.user_msg_param = &user;
	bool passed          = CheckText(param, user.msg, "user message");
	param.mode           = mode_progress_bar;
	passed               = CheckText(param, "", "progress bar mode") && passed;
	param.mode           = mode_user_msg;
	user.msg             = nullptr;
	passed               = CheckText(param, "", "null message") && passed;
	param.user_msg_param = nullptr;
	passed               = CheckText(param, "", "null user message param") && passed;
	return passed;
}
struct DialogDirName {
	char data[32];
};

struct DialogResult {
	int32_t  mode;
	int32_t  result;
	int32_t  button_id;
	uint32_t pad0;
	void*    dir_name;
	void*    param;
	void*    user_data;
	uint8_t  reserved[32];
};
static_assert(sizeof(DialogResult) == 72);

constexpr int ERROR_PARAM_INVALID = static_cast<int>(0x81360003u);

// Upstream also refuses calls in the wrong dialog state; our dialog keeps answering them
// as before, so only the argument checks are tested here.
bool TestInvalidArguments() {
	bool passed = CheckStatus(Save::SaveDataDialogOpen(nullptr), ERROR_PARAM_INVALID,
	                          "open null param");
	passed = CheckStatus(Save::SaveDataDialogGetResult(nullptr), ERROR_PARAM_INVALID,
	                     "get result nullptr") &&
	         passed;
	passed = CheckStatus(Save::SaveDataDialogProgressBarSetValue(10, 50), ERROR_PARAM_INVALID,
	                     "invalid progress bar target") &&
	         passed;
	passed = CheckStatus(Save::SaveDataDialogProgressBarInc(-1, 5), ERROR_PARAM_INVALID,
	                     "negative progress bar target") &&
	         passed;
	return passed;
}

bool CheckProgress(uint32_t expected, const char* stage) {
	return CheckStatus(static_cast<int>(Save::SaveDataDialogGetProgressBarValue(0)),
	                   static_cast<int>(expected), stage);
}

bool TestProgressBar(Param& param) {
	bool passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, "open for progress bar test");
	passed = CheckStatus(Save::SaveDataDialogProgressBarSetValue(0, 45), 0, "progress bar set 45") &&
	         CheckProgress(45, "progress bar value 45") && passed;
	passed = CheckStatus(Save::SaveDataDialogProgressBarInc(0, 30), 0, "progress bar inc 30") &&
	         CheckProgress(75, "progress bar value 75") && passed;
	passed = CheckStatus(Save::SaveDataDialogProgressBarInc(0, 0xffffffffu), 0,
	                     "progress bar inc clamp") &&
	         CheckProgress(100, "progress bar clamped to 100") && passed;
	passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, "reopen") &&
	         CheckProgress(0, "progress bar reset by Open") && passed;
	passed = CheckStatus(Save::SaveDataDialogClose(nullptr), 0, "close after progress bar test") &&
	         passed;
	return passed;
}

bool CheckResultDir(Items& items, const char* expected, const char* stage) {
	int   user_tag = 0xbeef;
	Param param {};
	param.base.size = sizeof(BaseParam);
	param.size      = sizeof(Param);
	param.mode      = 3;
	param.items     = &items;
	param.user_data = &user_tag;
	bool passed     = CheckStatus(Save::SaveDataDialogOpen(&param), 0, stage);
	passed          = CheckStatus(Save::SaveDataDialogClose(nullptr), 0, stage) && passed;

	DialogDirName out_dir {};
	DialogResult  res {};
	std::memset(res.reserved, 0xcc, sizeof(res.reserved));
	res.param    = &res;
	res.dir_name = &out_dir;
	passed       = CheckStatus(Save::SaveDataDialogGetResult(&res), 0, stage) && passed;
	if (res.mode != 3 || res.result != 0 || res.button_id != 1 || res.user_data != &user_tag ||
	    res.param != nullptr || res.reserved[0] != 0 || res.reserved[31] != 0 ||
	    std::strcmp(out_dir.data, expected) != 0) {
		std::fprintf(stderr, "SaveDataDialogTests: %s: GetResult returned dir=%s mode=%d\n", stage,
		             out_dir.data, res.mode);
		passed = false;
	}
	return passed;
}

bool TestResultsAndFocus() {
	DialogDirName focus_name {};
	std::snprintf(focus_name.data, sizeof(focus_name.data), "SAVEDIR99");
	DialogDirName list[3] {};
	std::snprintf(list[1].data, sizeof(list[1].data), "SAVEDIR01");
	std::snprintf(list[2].data, sizeof(list[2].data), "SAVEDIR02");

	Items items {};
	items.user_id        = 1000;
	items.focus_dir_name = &focus_name;
	bool passed          = CheckResultDir(items, "SAVEDIR99", "focus dir name");

	items.focus_dir_name = nullptr;
	items.dir_names      = list;
	items.dir_names_num  = 3;
	items.focus_pos      = 2;
	passed               = CheckResultDir(items, "SAVEDIR02", "focus position") && passed;

	items.focus_pos = 7; // Out of range: the first named entry is used, as before.
	passed          = CheckResultDir(items, "SAVEDIR01", "first named entry") && passed;
	return passed;
}

bool TestConcurrentAccess(Param& param) {
	bool passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, "open before thread test");
	std::vector<std::thread> workers;
	for (int i = 0; i < 8; ++i) {
		workers.emplace_back([i]() {
			for (int iter = 0; iter < 100; ++iter) {
				if (i % 3 == 0) {
					Save::SaveDataDialogGetStatus();
					Save::SaveDataDialogIsReadyToDisplay();
				} else if (i % 3 == 1) {
					Save::SaveDataDialogProgressBarSetValue(0, 50);
					Save::SaveDataDialogProgressBarInc(0, 1);
					Save::SaveDataDialogGetProgressBarValue(0);
				} else {
					Save::SaveDataDialogUpdateStatus();
				}
			}
		});
	}
	for (auto& w: workers) {
		w.join();
	}
	passed = CheckStatus(Save::SaveDataDialogTerminate(), 0, "terminate after thread test") && passed;
	passed = CheckStatus(Save::SaveDataDialogInitialize(), 0, "reinit after thread test") && passed;
	return passed;
}

} // namespace

int main(int argc, char** argv) {
	const bool consistency_only = argc == 2 && std::strcmp(argv[1], "--consistency-only") == 0;
	if (argc != 1 && !consistency_only) {
		std::fprintf(stderr, "usage: SaveDataDialogTests [--consistency-only]\n");
		return 2;
	}
	Items items {};
	items.user_id       = 1000;
	items.dir_names_num = 1; // No save-data information is displayed with a null dir_names.
	UserMessage message {};
	message.message = "Status polling";
	Param param {};
	param.base.size = sizeof(BaseParam);
	param.base.magic =
	    static_cast<uint32_t>(0xc0d1a109u + reinterpret_cast<uintptr_t>(&param.base));
	param.size         = sizeof(Param);
	param.mode         = 2; // USER_MSG
	param.display_type = 1; // SAVE
	param.items        = &items;
	param.user_message = &message;

	if (Libs::Dialog::CommonDialog::CommonDialogInitialize() != 0 ||
	    Save::SaveDataDialogInitialize() != 0) {
		return 2;
	}
	bool passed = CheckLatestStatus("initialized");
	if (Save::SaveDataDialogOpen(&param) != 0) {
		return 2;
	}
	passed = CheckLatestStatus("first poll after Open") && passed;
	passed = CheckLatestStatus("second poll after Open") && passed;
	if (!consistency_only) {
		passed = TestMsgDialogUserText() && passed;
		passed = TestRunningThenFinished(param) && passed;
		passed = TestCloseAndReset(param) && passed;
		passed = TestInvalidArguments() && passed;
		passed = TestProgressBar(param) && passed;
		passed = TestResultsAndFocus() && passed;
		passed = TestConcurrentAccess(param) && passed;
	}
	Save::SaveDataDialogTerminate();
	passed = CheckLatestStatus("terminated") && passed;
	return passed ? 0 : 1;
}
