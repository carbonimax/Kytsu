#include "libs/dialog.h"
#include "libs/saveDataMemoryTypes.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace Loader::Timer {
double GetTimeMs() {
	return 0.0;
}
} // namespace Loader::Timer

namespace Libs::SaveData {
// Stands for the save folder: SAVEDIR02 is the newest save, SAVEDIR03 the oldest, and SAVEDIR04 has
// no readable metadata.
bool SaveDataGetDisplayParam(int32_t user_id, const SceSaveDataTitleId* /*title_id*/,
                             const SceSaveDataDirName& dir_name, SaveDataParam* param) {
	const std::string name = dir_name.data;
	if (user_id != 1000 || (name != "SAVEDIR01" && name != "SAVEDIR02" && name != "SAVEDIR03")) {
		return false;
	}
	*param = {};
	std::snprintf(param->title, sizeof(param->title), "Slot %c", name.back());
	std::snprintf(param->sub_title, sizeof(param->sub_title), "Chapter %c", name.back());
	param->mtime = name.back() == '2' ? 3000000 : (name.back() == '1' ? 2000000 : 1000000);
	return true;
}
} // namespace Libs::SaveData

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

namespace Msg  = Libs::Dialog::MsgDialog;
namespace Host = Libs::Dialog::SystemDialog;

struct MsgButtons {
	const char* first;
	const char* second;
	uint8_t     reserved[32];
};

struct MsgSystemMessage {
	int32_t type;
	uint8_t reserved[32];
};

struct MsgResult {
	int32_t mode      = -1;
	int32_t result    = -1;
	int32_t button_id = -1;
	uint8_t reserved[32] {};
};

constexpr int ERROR_NOT_FINISHED = static_cast<int>(0x80B80005u);
constexpr int CHOICE_NONE        = -1;

bool CheckMsgResult(int code, int result, int button, const char* stage) {
	MsgResult out;
	bool      passed = CheckStatus(Msg::MsgDialogGetResult(&out), code, stage);
	passed           = CheckStatus(out.result, result, stage) && passed;
	return CheckStatus(out.button_id, button, stage) && passed;
}

// Labels are joined with '|'; '*' marks the focus and '-' the cancel choice.
std::string Describe(const Host::Content& content) {
	std::string text;
	for (size_t i = 0; i < content.choices.size(); ++i) {
		text += i == 0 ? "" : "|";
		text += i == content.focus ? "*" : "";
		text += content.cancel == i ? "-" : "";
		text += content.choices[i].label;
	}
	return text;
}

// Opens the message, checks what the player sees, then picks a choice (or closes it as the title).
bool TestMsgAnswer(const MsgParam& param, const char* text, const char* buttons, int choice,
                   int result, int button) {
	bool passed = CheckStatus(Msg::MsgDialogInitialize(), 0, buttons);
	passed      = CheckStatus(Msg::MsgDialogOpen(&param), 0, buttons) && passed;
	for (int poll = 0; poll < 3; ++poll) {
		passed = CheckStatus(Msg::MsgDialogUpdateStatus(), 2, buttons) && passed;
	}
	passed = CheckMsgResult(ERROR_NOT_FINISHED, 1, 0, buttons) && passed;

	Host::HostSnapshot shown {};
	if (!Host::GetHostSnapshot(&shown) || shown.kind != Host::Kind::Message ||
	    shown.content == nullptr || shown.content->text != text ||
	    Describe(*shown.content) != buttons || !Host::GetVisualState().active ||
	    Host::GetVisualState().system_ui) {
		std::fprintf(stderr, "SaveDataDialogTests: %s: got \"%s\" %s\n", buttons,
		             shown.content ? shown.content->text.c_str() : "",
		             shown.content ? Describe(*shown.content).c_str() : "no window");
		return false;
	}
	const auto count = shown.content->choices.size();
	passed = !Host::HostChoose(shown.generation, count) && !Host::HostClose(shown.generation) &&
	         !Host::HostChoose(shown.generation + 1, 0) && passed;
	passed = CheckStatus(Msg::MsgDialogGetStatus(), 2, buttons) && passed;
	if (choice == CHOICE_NONE) {
		passed = CheckStatus(Msg::MsgDialogClose(), 0, buttons) && passed;
	} else {
		passed = Host::HostChoose(shown.generation, static_cast<size_t>(choice)) && passed;
	}
	passed = CheckStatus(Msg::MsgDialogUpdateStatus(), 3, buttons) && passed;
	passed = !Host::GetVisualState().active && !Host::HostChoose(shown.generation, 0) && passed;
	passed = CheckMsgResult(0, result, button, buttons) && passed;
	// A late close by the title must not replace the player's answer.
	passed = CheckStatus(Msg::MsgDialogClose(), 0, buttons) && passed;
	return CheckMsgResult(0, result, button, buttons) && passed;
}

bool TestMsgDialogAnswers() {
	const char*    text = "Delete this level?";
	MsgUserMessage user {};
	user.msg = text;
	MsgParam param {};
	param.size           = sizeof(MsgParam);
	param.mode           = 1;
	param.user_msg_param = &user;
	const auto test      = [&](int type, const char* buttons, int choice, int result, int button) {
		user.button_type = type;
		return TestMsgAnswer(param, text, buttons, choice, result, button);
	};
	bool passed = test(0, "*OK", 0, 0, 1);
	passed      = test(0, "*OK", CHOICE_NONE, 0, 0) && passed;
	passed      = test(1, "*Yes|No", 0, 0, 1) && passed;
	passed      = test(1, "*Yes|No", 1, 0, 2) && passed;
	passed      = test(2, "", CHOICE_NONE, 0, 0) && passed;
	passed      = test(3, "*OK|-Cancel", 0, 0, 1) && passed;
	passed      = test(3, "*OK|-Cancel", 1, 1, 0) && passed;
	passed      = test(5, "", CHOICE_NONE, 0, 0) && passed;
	passed      = test(6, "*-Cancel", 0, 1, 0) && passed;
	passed      = test(7, "Yes|*No", 1, 0, 2) && passed;
	passed      = test(8, "OK|*-Cancel", 0, 0, 1) && passed;
	passed      = test(99, "*-Close", 0, 1, 0) && passed;
	passed      = test(9, "*-Close", 0, 1, 0) && passed; // The labels are missing.
	MsgButtons labels {.first = "Keep", .second = "Discard", .reserved = {}};
	user.buttons_param = &labels;
	passed             = test(9, "*Keep|Discard", 1, 0, 2) && passed;

	MsgSystemMessage system {};
	system.type         = 4;
	param.mode          = 3;
	param.sys_msg_param = &system;
	passed = TestMsgAnswer(param, "The camera is not connected.", "*OK", 0, 0, 1) && passed;

	// What cannot be shown is over at once and never confirmed.
	system.type = 77;
	passed      = CheckStatus(Msg::MsgDialogOpen(&param), 0, "unknown system message") && passed;
	passed      = CheckStatus(Msg::MsgDialogGetStatus(), 3, "unknown system message") && passed;
	passed      = CheckMsgResult(0, 1, 0, "unknown system message") && passed;
	return passed;
}

void SetAutoAnswer(const char* value) {
#if defined(_WIN32)
	_putenv_s("KYTY_DIALOG_AUTO_ANSWER", value);
#else
	setenv("KYTY_DIALOG_AUTO_ANSWER", value, 1);
#endif
}

// The mode unattended sessions use: finished at once, "OK, first button", without a window.
bool TestMsgDialogAutoAnswer() {
	MsgUserMessage user {};
	user.msg         = "Automatic";
	user.button_type = 1;
	MsgParam param {};
	param.size           = sizeof(MsgParam);
	param.mode           = 1;
	param.user_msg_param = &user;
	SetAutoAnswer("1");
	bool passed = CheckStatus(Msg::MsgDialogOpen(&param), 0, "automatic message");
	passed      = CheckStatus(Msg::MsgDialogUpdateStatus(), 3, "automatic message") && passed;
	passed      = CheckMsgResult(0, 0, 1, "automatic message") && passed;
	passed      = CheckStatus(Host::GetVisualState().active, 0, "automatic window") && passed;
	param.mode  = 2;
	passed      = CheckStatus(Msg::MsgDialogOpen(&param), 0, "automatic progress bar") && passed;
	passed      = CheckStatus(Msg::MsgDialogUpdateStatus(), 2, "automatic progress bar") && passed;
	passed      = CheckStatus(Msg::MsgDialogClose(), 0, "automatic progress bar") && passed;
	param.mode  = 1;
	for (const char* off: {"0", "yes", ""}) {
		SetAutoAnswer(off);
		passed = CheckStatus(Msg::MsgDialogOpen(&param), 0, "manual message") && passed;
		passed = CheckStatus(Msg::MsgDialogUpdateStatus(), 2, "manual message") && passed;
		passed = CheckStatus(Msg::MsgDialogClose(), 0, "manual message") && passed;
	}
	return passed;
}

bool TestMsgDialogReopenAndProgress() {
	MsgUserMessage user {};
	user.msg = "First";
	MsgParam param {};
	param.size           = sizeof(MsgParam);
	param.mode           = 1;
	param.user_msg_param = &user;
	Host::HostSnapshot first {};
	Host::HostSnapshot second {};
	bool               passed = Msg::MsgDialogOpen(&param) == 0 && Host::GetHostSnapshot(&first);
	user.msg                  = "Second";
	passed = Msg::MsgDialogOpen(&param) == 0 && Host::GetHostSnapshot(&second) && passed;
	// An answer to the first window must not reach the second one.
	passed = passed && second.content->text == "Second" && first.content->text == "First" &&
	         !Host::HostChoose(first.generation, 0) && Host::HostChoose(second.generation, 0);

	param.mode = 2;
	passed     = CheckStatus(Msg::MsgDialogOpen(&param), 0, "message progress bar") && passed;
	passed     = CheckStatus(Msg::MsgDialogUpdateStatus(), 2, "message progress bar") && passed;
	passed     = !Host::GetVisualState().active && !Host::GetHostSnapshot(&first) && passed;
	passed     = CheckMsgResult(0, 0, 1, "running message progress bar") && passed;
	passed     = CheckStatus(Msg::MsgDialogClose(), 0, "message progress bar") && passed;
	passed     = CheckStatus(Msg::MsgDialogGetStatus(), 3, "message progress bar") && passed;
	passed     = CheckMsgResult(0, 0, 1, "closed message progress bar") && passed;

	param.mode = 1;
	passed     = Msg::MsgDialogOpen(&param) == 0 && Host::GetVisualState().active && passed;
	passed     = CheckStatus(Msg::MsgDialogTerminate(), 0, "terminate message") && passed;
	passed     = CheckStatus(Msg::MsgDialogGetStatus(), 0, "terminate message") && passed;
	if (!passed || Host::GetVisualState().active) {
		std::fprintf(stderr, "SaveDataDialogTests: message reopen or progress bar\n");
		return false;
	}
	return true;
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

struct NewItem {
	const char* title;
	const void* icon;
	size_t      icon_size;
	uint8_t     reserved[32];
};

struct SystemMessage {
	int32_t  type;
	uint32_t pad;
	uint64_t value;
	uint8_t  reserved[32];
};

bool CheckSaveResult(int code, int result, int button, const char* dir, const char* stage) {
	DialogDirName out_dir;
	std::memset(out_dir.data, 'x', sizeof(out_dir.data));
	DialogResult out {};
	out.dir_name = &out_dir;
	bool passed  = CheckStatus(Save::SaveDataDialogGetResult(&out), code, stage);
	passed       = CheckStatus(out.result, result, stage) && passed;
	passed       = CheckStatus(out.button_id, button, stage) && passed;
	if (std::string(out_dir.data, strnlen(out_dir.data, sizeof(out_dir.data))) != dir) {
		std::fprintf(stderr, "SaveDataDialogTests: %s: dir \"%.32s\", expected \"%s\"\n", stage,
		             out_dir.data, dir);
		passed = false;
	}
	return passed;
}

// Opens the dialog and checks what the player sees; the window stays open.
bool OpenSaveWindow(Param& param, const char* choices, const char* text, const char* stage,
                    Host::HostSnapshot* shown) {
	bool passed = CheckStatus(Save::SaveDataDialogOpen(&param), 0, stage);
	for (int poll = 0; poll < 3; ++poll) {
		passed = CheckStatus(Save::SaveDataDialogUpdateStatus(), 2, stage) && passed;
	}
	passed = CheckSaveResult(ERROR_NOT_FINISHED, 1, 0, "", stage) && passed;
	if (!Host::GetHostSnapshot(shown) || shown->content == nullptr ||
	    Describe(*shown->content) != choices || !shown->content->text.starts_with(text)) {
		std::fprintf(stderr, "SaveDataDialogTests: %s: got %s \"%s\"\n", stage,
		             shown->content ? Describe(*shown->content).c_str() : "no window",
		             shown->content ? shown->content->text.c_str() : "");
		return false;
	}
	return passed;
}

bool AnswerSaveWindow(const Host::HostSnapshot& shown, size_t choice, int result, int button,
                      const char* dir, const char* stage) {
	bool passed = !Host::HostChoose(shown.generation + 1, choice) &&
	              Host::HostChoose(shown.generation, choice);
	passed      = CheckStatus(Save::SaveDataDialogUpdateStatus(), 3, stage) && passed;
	passed      = CheckSaveResult(0, result, button, dir, stage) && passed;
	passed      = CheckStatus(Save::SaveDataDialogClose(nullptr), 0, stage) && passed;
	return CheckSaveResult(0, result, button, dir, stage) && passed;
}

bool TestSaveList() {
	DialogDirName list[4] {};
	for (int i = 0; i < 4; ++i) {
		std::snprintf(list[i].data, sizeof(list[i].data), "SAVEDIR0%d", i + 1);
	}
	DialogDirName focus {};
	NewItem new_item {.title = "Create a save", .icon = nullptr, .icon_size = 0, .reserved = {}};
	Items   items {};
	items.user_id       = 1000;
	items.dir_names     = list;
	items.dir_names_num = 4;
	items.new_item      = &new_item;
	Param param {};
	param.size         = sizeof(Param);
	param.mode         = 1;
	param.display_type = 1; // SAVE
	param.items        = &items;

	Host::HostSnapshot shown {};
	const char*        all = "*Create a save|Slot 1|Slot 2|Slot 3|SAVEDIR04|-Cancel";
	bool passed = OpenSaveWindow(param, all, "Select where to save.", "save list", &shown);
	passed      = passed && shown.content->choices[1].details.starts_with("Chapter 1\n1970-01-") &&
	              shown.content->choices[4].details.empty() && shown.content->choices[4].entry &&
	              !shown.content->choices[5].entry;
	passed      = AnswerSaveWindow(shown, 0, 0, 0, "", "new save") && passed;
	passed      = OpenSaveWindow(param, all, "", "save list again", &shown) && passed;
	passed      = AnswerSaveWindow(shown, 2, 0, 0, "SAVEDIR02", "second save") && passed;
	passed      = OpenSaveWindow(param, all, "", "save list to cancel", &shown) && passed;
	passed      = AnswerSaveWindow(shown, 5, 1, 0, "", "cancelled list") && passed;
	passed      = OpenSaveWindow(param, all, "", "save list to close", &shown) && passed;
	passed      = CheckStatus(Save::SaveDataDialogClose(nullptr), 0, "closed list") && passed;
	passed      = CheckSaveResult(0, 1, 0, "", "closed list") && passed;

	// The focus the title gives, with and without the "new save" line.
	struct FocusCase {
		int         position;
		const char* dir_name;
		const char* with_new;
		const char* without_new;
	};
	const auto label = [&](const Host::HostSnapshot& window) {
		return window.content != nullptr ? window.content->choices[window.content->focus].label
		                                 : std::string("no window");
	};
	for (const FocusCase& test: {FocusCase {0, nullptr, "Create a save", "Slot 1"},
	                             FocusCase {1, nullptr, "SAVEDIR04", "SAVEDIR04"},
	                             FocusCase {2, nullptr, "Create a save", "Slot 1"},
	                             FocusCase {3, nullptr, "SAVEDIR04", "SAVEDIR04"},
	                             FocusCase {4, nullptr, "Slot 2", "Slot 2"},
	                             FocusCase {5, nullptr, "SAVEDIR04", "SAVEDIR04"},
	                             FocusCase {6, "SAVEDIR03", "Slot 3", "Slot 3"},
	                             FocusCase {6, "SAVEDIR99", "Create a save", "Cancel"},
	                             FocusCase {6, "", "Create a save", "Cancel"},
	                             FocusCase {6, nullptr, "Create a save", "Cancel"},
	                             FocusCase {7, "SAVEDIR03", "Create a save", "Cancel"},
	                             FocusCase {-1, nullptr, "Create a save", "Cancel"}}) {
		items.focus_pos      = test.position;
		items.focus_dir_name = test.dir_name != nullptr ? &focus : nullptr;
		std::snprintf(focus.data, sizeof(focus.data), "%s",
		              test.dir_name != nullptr ? test.dir_name : "");
		for (const bool with_new: {true, false}) {
			items.new_item     = with_new ? &new_item : nullptr;
			const char* wanted = with_new ? test.with_new : test.without_new;
			if (Save::SaveDataDialogOpen(&param) != 0 || !Host::GetHostSnapshot(&shown) ||
			    label(shown) != wanted) {
				std::fprintf(stderr, "SaveDataDialogTests: focus %d %s: got %s, expected %s\n",
				             test.position, test.dir_name != nullptr ? test.dir_name : "-",
				             label(shown).c_str(), wanted);
				passed = false;
			}
		}
	}

	// "New save" belongs to saving only, and has a name of its own when the title gives none.
	items.focus_pos    = 0;
	items.new_item     = &new_item;
	param.display_type = 2; // LOAD
	passed             = OpenSaveWindow(param, "*Slot 1|Slot 2|Slot 3|SAVEDIR04|-Cancel",
	                                    "Select the save to load.", "load list", &shown) &&
	                     passed;
	param.display_type = 1;
	new_item.title     = nullptr;
	items.dir_names    = nullptr;
	passed =
	    OpenSaveWindow(param, "*New save|-Cancel", "Select where", "first save", &shown) && passed;
	items.new_item = nullptr;
	passed = OpenSaveWindow(param, "*-Cancel", "There is no save.", "empty list", &shown) && passed;
	param.items = nullptr;
	passed = OpenSaveWindow(param, "*-Cancel", "There is no save.", "null items", &shown) && passed;
	return AnswerSaveWindow(shown, 0, 1, 0, "", "null items") && passed;
}

bool TestSaveMessages() {
	DialogDirName name {};
	std::snprintf(name.data, sizeof(name.data), "SAVEDIR01");
	Items items {};
	items.user_id       = 1000;
	items.dir_names     = &name;
	items.dir_names_num = 1;
	UserMessage message {};
	message.message = "Replace it?";
	SystemMessage system {};
	uint32_t      error[9] {0x80a10002u};
	Param         param {};
	param.size           = sizeof(Param);
	param.display_type   = 1;
	param.items          = &items;
	param.user_message   = &message;
	param.system_message = &system;
	param.error_code     = error;

	Host::HostSnapshot shown {};
	param.mode          = 2;
	message.button_type = 1;
	bool passed = OpenSaveWindow(param, "Yes|*No", "Replace it?\n\nSlot 1\nChapter 1\n1970-",
	                             "save question", &shown);
	passed      = AnswerSaveWindow(shown, 1, 0, 2, "SAVEDIR01", "save question: no") && passed;
	passed = OpenSaveWindow(param, "Yes|*No", "Replace it?", "save question", &shown) && passed;
	passed = AnswerSaveWindow(shown, 0, 0, 1, "SAVEDIR01", "save question: yes") && passed;
	message.button_type = 3;
	passed = OpenSaveWindow(param, "OK|*-Cancel", "Replace it?", "OK or cancel", &shown) && passed;
	passed = AnswerSaveWindow(shown, 1, 1, 0, "SAVEDIR01", "OK or cancel") && passed;
	message.button_type = 5; // Only the message dialog has more button sets.
	passed = OpenSaveWindow(param, "*-Close", "Replace it?", "unknown buttons", &shown) && passed;
	message.button_type = 2;
	passed              = OpenSaveWindow(param, "", "Replace it?", "no button", &shown) && passed;
	passed              = CheckStatus(Save::SaveDataDialogClose(nullptr), 0, "no button") && passed;
	passed              = CheckSaveResult(0, 0, 0, "", "no button") && passed;

	param.mode  = 3;
	system.type = 3;
	passed = OpenSaveWindow(param, "Yes|*No", "Do you want to overwrite this save?", "overwrite",
	                        &shown) &&
	         passed;
	system.type  = 4;
	system.value = 2;
	passed     = OpenSaveWindow(param, "*OK", "There is not enough space to save. Missing: 64 KiB.",
	                            "no space", &shown) &&
	             passed;
	param.mode = 4;
	passed     = OpenSaveWindow(param, "*OK", "An error has occurred.\nError code: 0x80A10002",
	                            "error code", &shown) &&
	             passed;
	passed     = AnswerSaveWindow(shown, 0, 0, 1, "SAVEDIR01", "error code") && passed;

	// What cannot be shown ends as cancelled, after the RUNNING update some titles wait for.
	param.mode  = 3;
	system.type = 99;
	passed      = TestRunningThenFinished(param) && passed;
	passed      = CheckSaveResult(0, 1, 0, "", "unknown system message") && passed;
	return CheckStatus(Host::GetVisualState().active, 0, "unknown system message") && passed;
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
	SetAutoAnswer("1"); // The polling and default answers below are those of the automatic mode.
	if (Save::SaveDataDialogOpen(&param) != 0) {
		return 2;
	}
	passed = CheckLatestStatus("first poll after Open") && passed;
	passed = CheckLatestStatus("second poll after Open") && passed;
	if (!consistency_only) {
		SetAutoAnswer("");
		passed = TestMsgDialogUserText() && passed;
		passed = TestMsgDialogAnswers() && passed;
		passed = TestMsgDialogAutoAnswer() && passed;
		passed = TestMsgDialogReopenAndProgress() && passed;
		passed = TestSaveList() && passed;
		passed = TestSaveMessages() && passed;
		SetAutoAnswer("1");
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
