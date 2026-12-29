#include "libs/dialog.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "libs/saveDataMemoryTypes.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <utility>

// NOLINTNEXTLINE(modernize-concat-nested-namespaces)
namespace Libs::Dialog {

namespace {

constexpr int DIALOG_STATUS_RUNNING  = 2;
constexpr int DIALOG_STATUS_FINISHED = 3;

// Answers shared by the message and save data dialogs (CommonDialog values, also used by the
// commerce and sign-in dialogs).
constexpr int DIALOG_RESULT_OK            = 0;
constexpr int DIALOG_RESULT_USER_CANCELED = 1;
constexpr int DIALOG_BUTTON_INVALID       = 0;
constexpr int DIALOG_BUTTON_1             = 1; // also OK and Yes
constexpr int DIALOG_BUTTON_2             = 2; // also No
constexpr int DIALOG_ERROR_NOT_FINISHED   = static_cast<int>(0x80B80005u);

using SystemDialog::Choice;
using SystemDialog::Content;

struct DialogState {
	int      status     = 0;
	uint64_t generation = 0;
	bool     hidden     = false; // runs without a window (progress bars)
	// Message and save data dialogs only.
	std::shared_ptr<const Content> content;
	Choice                         answer;
};

std::mutex  g_dialog_mutex;
DialogState g_error;
DialogState g_signin;
DialogState g_message;
DialogState g_save;
uint64_t    g_dialog_generation        = 0;
uint64_t    g_dialog_revision          = 0;
int32_t     g_error_code               = 0;
void (*g_dialog_visibility_callback)() = nullptr;

bool IsVisible(const DialogState& dialog) {
	return dialog.status == DIALOG_STATUS_RUNNING && !dialog.hidden;
}

void SetDialogStatus(DialogState& dialog, int status, std::unique_lock<std::mutex>& lock,
                     bool hidden = false) {
	const bool was_visible = IsVisible(dialog);
	dialog.status          = status;
	dialog.hidden          = hidden;
	// Opening a dialog over its running predecessor also counts: the old window's answer is stale.
	const bool visibility_changed = was_visible || IsVisible(dialog);
	if (visibility_changed) {
		g_dialog_revision++;
		if (IsVisible(dialog)) {
			dialog.generation = ++g_dialog_generation;
		}
	}
	const auto callback = visibility_changed ? g_dialog_visibility_callback : nullptr;
	lock.unlock();
	if (callback != nullptr) {
		callback();
	}
}

// Unattended sessions (KYTY_DIALOG_AUTO_ANSWER=1): no window, and the answer the emulator gave
// before it could draw these dialogs. Read at every Open, so a test can switch it.
bool AutoAnswer() {
	const char* value = std::getenv("KYTY_DIALOG_AUTO_ANSWER");
	return value != nullptr && std::strcmp(value, "1") == 0;
}

// Button sets of a message; the save data dialog uses the same values up to OkCancel.
enum class ButtonType : int32_t {
	Ok                  = 0,
	YesNo               = 1,
	None                = 2,
	OkCancel            = 3,
	Wait                = 5,
	WaitCancel          = 6,
	YesNoFocusNo        = 7,
	OkCancelFocusCancel = 8,
	TwoButtons          = 9,
};

void AddCancel(Content& content, const char* label) {
	content.cancel = content.choices.size();
	content.choices.push_back({.label     = label,
	                           .result    = DIALOG_RESULT_USER_CANCELED,
	                           .button_id = DIALOG_BUTTON_INVALID});
}

void AddButtons(Content& content, ButtonType type, const char* first = nullptr,
                const char* second = nullptr) {
	const auto add = [&](const char* label, int button_id) {
		content.choices.push_back({.label = label, .button_id = button_id});
	};
	switch (type) {
		case ButtonType::Ok: add("OK", DIALOG_BUTTON_1); return;
		case ButtonType::YesNo:
		case ButtonType::YesNoFocusNo:
			add("Yes", DIALOG_BUTTON_1);
			add("No", DIALOG_BUTTON_2);
			content.focus = type == ButtonType::YesNoFocusNo ? 1 : 0;
			return;
		case ButtonType::OkCancel:
		case ButtonType::OkCancelFocusCancel:
			add("OK", DIALOG_BUTTON_1);
			AddCancel(content, "Cancel");
			content.focus = type == ButtonType::OkCancelFocusCancel ? 1 : 0;
			return;
		case ButtonType::None:
		case ButtonType::Wait: return; // The title closes it.
		case ButtonType::WaitCancel: AddCancel(content, "Cancel"); return;
		case ButtonType::TwoButtons:
			if (first != nullptr && second != nullptr) {
				add(first, DIALOG_BUTTON_1);
				add(second, DIALOG_BUTTON_2);
				return;
			}
			break;
	}
	// Unknown buttons: the player can only leave the message, never confirm it.
	AddCancel(content, "Close");
}

} // namespace

namespace SystemDialog {

bool GetHostSnapshot(HostSnapshot* snapshot) {
	std::scoped_lock lock(g_dialog_mutex);
	if (g_signin.status == DIALOG_STATUS_RUNNING) {
		*snapshot = {Kind::Signin, g_signin.generation, 0, nullptr};
		return true;
	}
	if (g_error.status == DIALOG_STATUS_RUNNING) {
		*snapshot = {Kind::Error, g_error.generation, g_error_code, nullptr};
		return true;
	}
	if (IsVisible(g_message)) {
		*snapshot = {Kind::Message, g_message.generation, 0, g_message.content};
		return true;
	}
	if (IsVisible(g_save)) {
		*snapshot = {Kind::Message, g_save.generation, 0, g_save.content};
		return true;
	}
	return false;
}

VisualState GetVisualState() noexcept {
	std::scoped_lock lock(g_dialog_mutex);
	const bool       signin    = g_signin.status == DIALOG_STATUS_RUNNING;
	const bool       system_ui = g_error.status == DIALOG_STATUS_RUNNING || signin;
	return {system_ui || IsVisible(g_message) || IsVisible(g_save), system_ui, signin,
	        g_dialog_revision};
}

void SetVisibilityCallback(void (*callback)()) {
	std::scoped_lock lock(g_dialog_mutex);
	g_dialog_visibility_callback = callback;
}

bool HostClose(uint64_t generation) {
	std::unique_lock lock(g_dialog_mutex);
	auto&            dialog = g_signin.status == DIALOG_STATUS_RUNNING ? g_signin : g_error;
	if (dialog.status != DIALOG_STATUS_RUNNING || generation != dialog.generation) {
		return false;
	}
	SetDialogStatus(dialog, DIALOG_STATUS_FINISHED, lock);
	return true;
}

bool HostChoose(uint64_t generation, size_t choice) {
	std::unique_lock lock(g_dialog_mutex);
	auto&            dialog = IsVisible(g_message) ? g_message : g_save;
	if (!IsVisible(dialog) || generation != dialog.generation ||
	    choice >= dialog.content->choices.size()) {
		return false;
	}
	dialog.answer = dialog.content->choices[choice];
	SetDialogStatus(dialog, DIALOG_STATUS_FINISHED, lock);
	return true;
}

} // namespace SystemDialog

namespace CommonDialog {

LIB_NAME("CommonDialog", "CommonDialog");

int KYTY_SYSV_ABI CommonDialogInitialize() {
	PRINT_NAME();

	return OK;
}

bool KYTY_SYSV_ABI CommonDialogIsUsed() {
	PRINT_NAME();

	return false;
}

} // namespace CommonDialog

namespace LoginDialog {

LIB_NAME("LoginDialog", "LoginDialog");

constexpr int LOGIN_STATUS_NONE        = 0;
constexpr int LOGIN_STATUS_INITIALIZED = 1;
constexpr int LOGIN_STATUS_RUNNING     = 2;
constexpr int LOGIN_STATUS_FINISHED    = 3;
constexpr int LOGIN_RESULT_OK          = 0;
constexpr int LOGIN_MODE_ALL_USERS     = 0;
constexpr int LOGIN_MODE_NOT_LOGGED_IN = 1;
constexpr int LOGIN_USER_INVALID       = -1;

constexpr int LOGIN_ERROR_NOT_INITIALIZED     = static_cast<int>(0x81340001u);
constexpr int LOGIN_ERROR_ALREADY_INITIALIZED = static_cast<int>(0x81340002u);
constexpr int LOGIN_ERROR_PARAM_INVALID       = static_cast<int>(0x81340003u);
constexpr int LOGIN_ERROR_INVALID_STATE       = static_cast<int>(0x81340005u);

struct LoginDialogResult {
	int32_t result;
	int32_t selected_user;
	int32_t reserved[2];
};

struct LoginDialogParam {
	int32_t size;
	int32_t mode;
	int32_t exclude_users_from_login_list[4];
	int32_t exclude_users_from_logout_list[4];
	int32_t initial_focus;
	int32_t reserved[5];
};

static_assert(sizeof(LoginDialogResult) == 16);
static_assert(sizeof(LoginDialogParam) == 64);

static int g_login_status        = LOGIN_STATUS_NONE;
static int g_login_selected_user = LOGIN_USER_INVALID;

int KYTY_SYSV_ABI LoginDialogInitialize() {
	PRINT_NAME();

	if (g_login_status != LOGIN_STATUS_NONE) {
		return LOGIN_ERROR_ALREADY_INITIALIZED;
	}

	g_login_status        = LOGIN_STATUS_INITIALIZED;
	g_login_selected_user = Config::GetUserId();

	return OK;
}

int KYTY_SYSV_ABI LoginDialogTerminate() {
	PRINT_NAME();

	if (g_login_status == LOGIN_STATUS_NONE) {
		return LOGIN_ERROR_NOT_INITIALIZED;
	}

	g_login_status        = LOGIN_STATUS_NONE;
	g_login_selected_user = LOGIN_USER_INVALID;

	return OK;
}

int KYTY_SYSV_ABI LoginDialogOpen(const void* param) {
	PRINT_NAME();

	if (g_login_status != LOGIN_STATUS_INITIALIZED && g_login_status != LOGIN_STATUS_FINISHED) {
		return LOGIN_ERROR_INVALID_STATE;
	}
	if (param == nullptr) {
		return LOGIN_ERROR_PARAM_INVALID;
	}

	const auto* p = static_cast<const LoginDialogParam*>(param);
	if (p->size != sizeof(LoginDialogParam) ||
	    (p->mode != LOGIN_MODE_ALL_USERS && p->mode != LOGIN_MODE_NOT_LOGGED_IN)) {
		return LOGIN_ERROR_PARAM_INVALID;
	}

	g_login_selected_user =
	    p->initial_focus != LOGIN_USER_INVALID ? p->initial_focus : Config::GetUserId();

	LOGF("\t size          = %d\n"
	     "\t mode          = %d\n"
	     "\t initial_focus = %d\n"
	     "\t selected_user = %d\n",
	     p->size, p->mode, p->initial_focus, g_login_selected_user);

	g_login_status = LOGIN_STATUS_RUNNING;

	return OK;
}

int KYTY_SYSV_ABI LoginDialogClose() {
	PRINT_NAME();

	if (g_login_status == LOGIN_STATUS_NONE) {
		return LOGIN_ERROR_NOT_INITIALIZED;
	}

	g_login_status = LOGIN_STATUS_FINISHED;

	return OK;
}

int KYTY_SYSV_ABI LoginDialogUpdateStatus() {
	PRINT_NAME();

	if (g_login_status == LOGIN_STATUS_RUNNING) {
		g_login_status = LOGIN_STATUS_FINISHED;
	}

	return g_login_status;
}

int KYTY_SYSV_ABI LoginDialogGetStatus() {
	PRINT_NAME();

	return g_login_status;
}

int KYTY_SYSV_ABI LoginDialogGetResult(void* result) {
	PRINT_NAME();

	if (g_login_status == LOGIN_STATUS_NONE) {
		return LOGIN_ERROR_NOT_INITIALIZED;
	}
	if (result == nullptr) {
		return LOGIN_ERROR_PARAM_INVALID;
	}

	auto* r          = static_cast<LoginDialogResult*>(result);
	r->result        = LOGIN_RESULT_OK;
	r->selected_user = g_login_selected_user;
	r->reserved[0]   = 0;
	r->reserved[1]   = 0;

	return OK;
}

void KYTY_SYSV_ABI LoginDialogParamInitialize(void* param) {
	PRINT_NAME();

	if (param == nullptr) {
		return;
	}

	auto* p = static_cast<LoginDialogParam*>(param);
	std::memset(p, 0, sizeof(LoginDialogParam));
	p->size = sizeof(LoginDialogParam);
	for (int i = 0; i < 4; i++) {
		p->exclude_users_from_login_list[i]  = LOGIN_USER_INVALID;
		p->exclude_users_from_logout_list[i] = LOGIN_USER_INVALID;
	}
	p->initial_focus = LOGIN_USER_INVALID;
}

} // namespace LoginDialog

namespace SigninDialog {

LIB_NAME("SigninDialog", "SigninDialog");

constexpr int SIGNIN_STATUS_NONE          = 0;
constexpr int SIGNIN_STATUS_INITIALIZED   = 1;
constexpr int SIGNIN_STATUS_RUNNING       = 2;
constexpr int SIGNIN_STATUS_FINISHED      = 3;
constexpr int SIGNIN_RESULT_USER_CANCELED = 1;

constexpr int SIGNIN_ERROR_NOT_INITIALIZED     = static_cast<int>(0x81350001u);
constexpr int SIGNIN_ERROR_ALREADY_INITIALIZED = static_cast<int>(0x81350002u);
constexpr int SIGNIN_ERROR_PARAM_INVALID       = static_cast<int>(0x81350003u);
constexpr int SIGNIN_ERROR_INVALID_STATE       = static_cast<int>(0x81350005u);
constexpr int SIGNIN_ERROR_INVALID_USER_ID     = static_cast<int>(0x81350007u);

struct SigninDialogResult {
	int32_t result;
	int32_t reserved[3];
};

struct SigninDialogParam {
	int32_t size;
	int32_t user_id;
	int32_t reserved[2];
};

static_assert(sizeof(SigninDialogResult) == 16);
static_assert(sizeof(SigninDialogParam) == 16);

int KYTY_SYSV_ABI SigninDialogInitialize() {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);
	if (g_signin.status != SIGNIN_STATUS_NONE) {
		return SIGNIN_ERROR_ALREADY_INITIALIZED;
	}
	g_signin.status = SIGNIN_STATUS_INITIALIZED;
	return OK;
}

int KYTY_SYSV_ABI SigninDialogTerminate() {
	PRINT_NAME();
	std::unique_lock lock(g_dialog_mutex);
	if (g_signin.status == SIGNIN_STATUS_NONE) {
		return SIGNIN_ERROR_NOT_INITIALIZED;
	}
	SetDialogStatus(g_signin, SIGNIN_STATUS_NONE, lock);
	return OK;
}

int KYTY_SYSV_ABI SigninDialogOpen(const void* param) {
	PRINT_NAME();
	std::unique_lock lock(g_dialog_mutex);
	if (g_signin.status == SIGNIN_STATUS_NONE) {
		return SIGNIN_ERROR_NOT_INITIALIZED;
	}
	if (g_signin.status != SIGNIN_STATUS_INITIALIZED && g_signin.status != SIGNIN_STATUS_FINISHED) {
		return SIGNIN_ERROR_INVALID_STATE;
	}
	if (param == nullptr) {
		return SIGNIN_ERROR_PARAM_INVALID;
	}
	const auto* p = static_cast<const SigninDialogParam*>(param);
	if (p->size != sizeof(SigninDialogParam) || p->reserved[0] != 0 || p->reserved[1] != 0) {
		return SIGNIN_ERROR_PARAM_INVALID;
	}
	if (p->user_id != Config::GetUserId()) {
		return SIGNIN_ERROR_INVALID_USER_ID;
	}
	SetDialogStatus(g_signin, SIGNIN_STATUS_RUNNING, lock);
	return OK;
}

int KYTY_SYSV_ABI SigninDialogClose() {
	PRINT_NAME();
	std::unique_lock lock(g_dialog_mutex);
	if (g_signin.status == SIGNIN_STATUS_NONE) {
		return SIGNIN_ERROR_NOT_INITIALIZED;
	}
	SetDialogStatus(g_signin, SIGNIN_STATUS_FINISHED, lock);
	return OK;
}

int KYTY_SYSV_ABI SigninDialogUpdateStatus() {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);
	return g_signin.status;
}

int KYTY_SYSV_ABI SigninDialogGetStatus() {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);
	return g_signin.status;
}

int KYTY_SYSV_ABI SigninDialogGetResult(void* result) {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);
	if (g_signin.status == SIGNIN_STATUS_NONE) {
		return SIGNIN_ERROR_NOT_INITIALIZED;
	}
	if (g_signin.status != SIGNIN_STATUS_FINISHED) {
		return SIGNIN_ERROR_INVALID_STATE;
	}
	if (result == nullptr) {
		return SIGNIN_ERROR_PARAM_INVALID;
	}
	auto* r        = static_cast<SigninDialogResult*>(result);
	r->result      = SIGNIN_RESULT_USER_CANCELED;
	r->reserved[0] = 0;
	r->reserved[1] = 0;
	r->reserved[2] = 0;
	return OK;
}

} // namespace SigninDialog

namespace SaveDataDialog {

LIB_NAME("SaveDataDialog", "SaveDataDialog");

constexpr int SAVE_STATUS_NONE        = 0;
constexpr int SAVE_STATUS_INITIALIZED = 1;
constexpr int SAVE_STATUS_RUNNING     = 2;
constexpr int SAVE_STATUS_FINISHED    = 3;
constexpr int SAVE_MODE_LIST          = 1;
constexpr int SAVE_MODE_USER_MSG      = 2;
constexpr int SAVE_MODE_SYSTEM_MSG    = 3;
constexpr int SAVE_MODE_ERROR_CODE    = 4;
constexpr int SAVE_MODE_PROGRESS_BAR  = 5;
constexpr int SAVE_DISPLAY_SAVE       = 1;
constexpr int SAVE_DISPLAY_LOAD       = 2;
constexpr int SAVE_DISPLAY_DELETE     = 3;

constexpr int SAVE_DATA_DIALOG_ERROR_PARAM_INVALID = static_cast<int>(0x81360003u);

constexpr size_t   MAX_PROGRESS_BAR_TARGETS = 4;
constexpr uint32_t MAX_LIST_ENTRIES         = 1024; // the most a title can have
constexpr uint64_t SAVE_BLOCK_KIB           = 32;

struct SaveDataDialogParam {
	uint8_t  base_param[48];
	int32_t  size;
	int32_t  mode;
	int32_t  disp_type;
	uint32_t pad0;
	void*    anim_param;
	void*    items;
	void*    user_msg_param;
	void*    sys_msg_param;
	void*    error_code_param;
	void*    prog_bar_param;
	void*    user_data;
	void*    option_param;
	void*    wizard_param;
	uint8_t  reserved[16];
};
static_assert(sizeof(SaveDataDialogParam) == 152);

using SaveDataDirName = SaveData::SceSaveDataDirName;

struct SaveDataDialogNewItem {
	const char* title;
	const void* icon;
	size_t      icon_size;
	uint8_t     reserved[32];
};
static_assert(sizeof(SaveDataDialogNewItem) == 56);

struct SaveDataDialogItems {
	int32_t                             user_id;
	uint32_t                            pad0;
	const SaveData::SceSaveDataTitleId* title_id;
	const SaveDataDirName*              dir_names;
	uint32_t                            dir_names_num;
	uint32_t                            pad1;
	const SaveDataDialogNewItem*        new_item;
	int32_t                             focus_pos;
	uint32_t                            pad2;
	const SaveDataDirName*              focus_dir_name;
	int32_t                             item_style;
	uint8_t                             reserved[36];
};
static_assert(sizeof(SaveDataDialogItems) == 96);

struct SaveDataDialogUserMessage {
	int32_t     button_type;
	int32_t     message_type;
	const char* message;
	uint8_t     reserved[32];
};
static_assert(sizeof(SaveDataDialogUserMessage) == 48);

struct SaveDataDialogSystemMessage {
	int32_t  type;
	uint32_t pad;
	uint64_t value;
	uint8_t  reserved[32];
};
static_assert(sizeof(SaveDataDialogSystemMessage) == 48);

struct SaveDataDialogErrorCode {
	uint32_t code;
	uint8_t  reserved[32];
};
static_assert(sizeof(SaveDataDialogErrorCode) == 36);

// The entry that starts selected.
enum class SaveDataFocus : int32_t {
	ListHead   = 0,
	ListTail   = 1,
	DataHead   = 2,
	DataTail   = 3,
	DataLatest = 4,
	DataOldest = 5,
	DirName    = 6,
};

struct SaveDataDialogResult {
	int32_t  mode;
	int32_t  result;
	int32_t  button_id;
	uint32_t pad0;
	void*    dir_name;
	void*    param;
	void*    user_data;
	uint8_t  reserved[32];
};
static_assert(sizeof(SaveDataDialogResult) == 72);

// Guarded by g_dialog_mutex, with g_save.
static bool     g_save_running_polled = false;
static int      g_save_mode           = 0;
static void*    g_save_user_data      = nullptr;
static uint32_t g_save_progress_bar[MAX_PROGRESS_BAR_TARGETS] {};

static void ResetSaveDialog(int status) {
	std::unique_lock lock(g_dialog_mutex);
	g_save_running_polled = false;
	g_save_mode           = 0;
	g_save_user_data      = nullptr;
	g_save.answer         = {};
	std::fill(std::begin(g_save_progress_bar), std::end(g_save_progress_bar), 0u);
	SetDialogStatus(g_save, status, lock);
}

// A text array of the title or of a save file, which may lack its terminator.
template <size_t N>
static std::string BoundedText(const char (&text)[N]) {
	return {text, std::find(text, text + N, '\0')};
}

static std::string DateText(int64_t seconds) {
	const std::time_t time = static_cast<std::time_t>(seconds);
	std::tm           local {};
#if defined(_WIN32)
	if (localtime_s(&local, &time) != 0) {
#else
	if (localtime_r(&time, &local) == nullptr) {
#endif
		return {};
	}
	char text[32] {};
	std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &local);
	return text;
}

struct SaveEntry {
	Choice  choice;
	int64_t mtime = 0;
};

// A save without readable metadata is shown by its directory name.
static SaveEntry MakeEntry(const SaveDataDialogItems& items, const SaveDataDirName& name) {
	SaveEntry entry;
	entry.choice.dir_name = BoundedText(name.data);
	entry.choice.entry    = true;
	SaveData::SaveDataParam param {};
	if (SaveData::SaveDataGetDisplayParam(items.user_id, items.title_id, name, &param)) {
		entry.mtime        = param.mtime;
		entry.choice.label = BoundedText(param.title);
		for (const auto& line: {BoundedText(param.sub_title), BoundedText(param.detail),
		                        param.mtime != 0 ? DateText(param.mtime) : std::string()}) {
			if (!line.empty()) {
				entry.choice.details += (entry.choice.details.empty() ? "" : "\n") + line;
			}
		}
	}
	if (entry.choice.label.empty()) {
		entry.choice.label = entry.choice.dir_name;
	}
	return entry;
}

// The entry the title wants selected. When that is unclear, "new save" or else "Cancel", never an
// existing save: the title may overwrite the one it gets back.
static size_t ListFocus(const SaveDataDialogItems* items, const std::vector<SaveEntry>& saves,
                        bool has_new) {
	const size_t first  = has_new ? 1 : 0;
	const size_t unsure = has_new ? 0 : saves.size();
	if (items == nullptr || saves.empty()) {
		return unsure;
	}
	const auto older = [](const SaveEntry& a, const SaveEntry& b) { return a.mtime < b.mtime; };
	switch (static_cast<SaveDataFocus>(items->focus_pos)) {
		case SaveDataFocus::ListHead:
		// Stays on "new save" when there is one, rather than on a save that could be overwritten.
		case SaveDataFocus::DataHead: return 0;
		case SaveDataFocus::ListTail:
		case SaveDataFocus::DataTail: return first + saves.size() - 1;
		case SaveDataFocus::DataLatest:
			return first + (std::max_element(saves.begin(), saves.end(), older) - saves.begin());
		case SaveDataFocus::DataOldest:
			return first + (std::min_element(saves.begin(), saves.end(), older) - saves.begin());
		case SaveDataFocus::DirName:
			if (items->focus_dir_name != nullptr) {
				const auto name = BoundedText(items->focus_dir_name->data);
				for (size_t i = 0; i < saves.size(); i++) {
					if (saves[i].choice.dir_name == name) {
						return first + i;
					}
				}
			}
			return unsure;
	}
	return unsure;
}

static void AddList(Content& content, const SaveDataDialogParam& param) {
	const auto* items = static_cast<const SaveDataDialogItems*>(param.items);
	const bool  has_new =
	    items != nullptr && items->new_item != nullptr && param.disp_type == SAVE_DISPLAY_SAVE;
	if (has_new) {
		// The empty directory name is how the title knows that a new save was picked.
		const char* title = items->new_item->title;
		content.choices.push_back(
		    {.label = title != nullptr && *title != '\0' ? title : "New save", .entry = true});
	}
	std::vector<SaveEntry> saves;
	if (items != nullptr && items->dir_names != nullptr) {
		for (uint32_t i = 0; i < std::min(items->dir_names_num, MAX_LIST_ENTRIES); i++) {
			if (items->dir_names[i].data[0] != '\0') {
				saves.push_back(MakeEntry(*items, items->dir_names[i]));
			}
		}
	}
	content.focus = ListFocus(items, saves, has_new);
	for (auto& save: saves) {
		content.choices.push_back(std::move(save.choice));
	}
	switch (param.disp_type) {
		case SAVE_DISPLAY_SAVE: content.text = "Select where to save."; break;
		case SAVE_DISPLAY_LOAD: content.text = "Select the save to load."; break;
		case SAVE_DISPLAY_DELETE: content.text = "Select the save to delete."; break;
		default: content.text = "Select a save."; break;
	}
	if (content.choices.empty()) {
		content.text = "There is no save.";
	}
	// Always offered, even when the title disables the back button: the player must be able to
	// leave without choosing a save.
	AddCancel(content, "Cancel");
}

static const char* SaveActionName(int disp_type) {
	switch (disp_type) {
		case SAVE_DISPLAY_SAVE: return "save";
		case SAVE_DISPLAY_LOAD: return "load";
		case SAVE_DISPLAY_DELETE: return "delete";
		default: return nullptr;
	}
}

// The text and buttons of the messages the console words itself. False for an unknown one.
static bool AddSystemMessage(Content& content, const SaveDataDialogSystemMessage& message,
                             int disp_type) {
	const auto kib  = std::to_string(message.value * SAVE_BLOCK_KIB);
	const auto show = [&](std::string text, ButtonType buttons) {
		content.text = std::move(text);
		AddButtons(content, buttons);
		return true;
	};
	switch (message.type) {
		case 1: return show("There is no save.", ButtonType::Ok);
		case 2:
			if (const char* action = SaveActionName(disp_type); action != nullptr) {
				return show(std::string("Do you want to ") + action + " this data?",
				            ButtonType::YesNoFocusNo);
			}
			return false;
		case 3: return show("Do you want to overwrite this save?", ButtonType::YesNoFocusNo);
		case 4:
			return show("There is not enough space to save. Missing: " + kib + " KiB.",
			            ButtonType::Ok);
		case 5: return show("Please wait...", ButtonType::None);
		case 6: return show("This save is corrupted.", ButtonType::Ok);
		case 7: return show("Done.", ButtonType::Ok);
		case 8:
			return show("There is not enough space to save. Missing: " + kib +
			                " KiB. You can continue without saving.",
			            ButtonType::Ok);
		case 10: return show("The corrupted save was deleted.", ButtonType::Ok);
		case 11: return show("The corrupted save was replaced by a new one.", ButtonType::Ok);
		case 13:
			return show("This save is corrupted. Restore its backup?",
			            ButtonType::OkCancelFocusCancel);
		case 14:
			return show("The saves take too much space. Delete some to continue.", ButtonType::Ok);
		default: return false;
	}
}

static bool AddMessage(Content& content, const SaveDataDialogParam& param) {
	switch (param.mode) {
		case SAVE_MODE_USER_MSG: {
			const auto* user = static_cast<const SaveDataDialogUserMessage*>(param.user_msg_param);
			if (user == nullptr) {
				return false;
			}
			content.text    = user->message != nullptr ? user->message : "";
			const auto type = static_cast<ButtonType>(user->button_type);
			AddButtons(content, type <= ButtonType::OkCancel ? type : static_cast<ButtonType>(-1));
			// The title cannot ask for a focus here: start where one press loses nothing.
			content.focus = content.choices.empty() ? 0 : content.choices.size() - 1;
			return true;
		}
		case SAVE_MODE_SYSTEM_MSG: {
			const auto* system =
			    static_cast<const SaveDataDialogSystemMessage*>(param.sys_msg_param);
			return system != nullptr && AddSystemMessage(content, *system, param.disp_type);
		}
		case SAVE_MODE_ERROR_CODE: {
			const auto* error = static_cast<const SaveDataDialogErrorCode*>(param.error_code_param);
			if (error == nullptr) {
				return false;
			}
			char code[64] {};
			std::snprintf(code, sizeof(code), "An error has occurred.\nError code: 0x%08X",
			              error->code);
			content.text = code;
			AddButtons(content, ButtonType::Ok);
			return true;
		}
		default: return false;
	}
}

// What the player sees, or null when the request cannot be shown.
static std::shared_ptr<const Content> MakeContent(const SaveDataDialogParam& param) {
	auto content   = std::make_shared<Content>();
	content->title = "Saved data";
	if (param.mode == SAVE_MODE_LIST) {
		AddList(*content, param);
		return content;
	}
	if (!AddMessage(*content, param)) {
		return nullptr;
	}
	// The question is about one save: show which, and give its name back with every answer.
	const auto* items = static_cast<const SaveDataDialogItems*>(param.items);
	if (items != nullptr && items->dir_names != nullptr && items->dir_names_num != 0 &&
	    items->dir_names[0].data[0] != '\0') {
		const auto save = MakeEntry(*items, items->dir_names[0]).choice;
		content->text += "\n\n" + save.label + (save.details.empty() ? "" : "\n" + save.details);
		for (auto& choice: content->choices) {
			choice.dir_name = save.dir_name;
		}
	}
	return content;
}

// The save an unattended session gets: the focused directory, then the entry at the focus value,
// then the first named one.
static std::string AutoDirName(const SaveDataDialogItems* items) {
	if (items == nullptr) {
		return {};
	}
	if (items->focus_dir_name != nullptr && items->focus_dir_name->data[0] != '\0') {
		return BoundedText(items->focus_dir_name->data);
	}
	if (items->dir_names == nullptr) {
		return {};
	}
	if (items->focus_pos >= 0 && static_cast<uint32_t>(items->focus_pos) < items->dir_names_num &&
	    items->dir_names[items->focus_pos].data[0] != '\0') {
		return BoundedText(items->dir_names[items->focus_pos].data);
	}
	for (uint32_t i = 0; i < items->dir_names_num; i++) {
		if (items->dir_names[i].data[0] != '\0') {
			return BoundedText(items->dir_names[i].data);
		}
	}
	return {};
}

int KYTY_SYSV_ABI SaveDataDialogInitialize() {
	PRINT_NAME();

	ResetSaveDialog(SAVE_STATUS_INITIALIZED);

	return OK;
}

int KYTY_SYSV_ABI SaveDataDialogGetStatus() {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);

	return g_save.status;
}

int KYTY_SYSV_ABI SaveDataDialogUpdateStatus() {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);

	// Without a window, the answer is already there, but some games require a RUNNING update before
	// FINISHED. A progress bar has no button: it runs until the title closes it.
	if (g_save.status == SAVE_STATUS_RUNNING && g_save.hidden &&
	    g_save_mode != SAVE_MODE_PROGRESS_BAR) {
		if (g_save_running_polled) {
			g_save.status = SAVE_STATUS_FINISHED;
		}
		g_save_running_polled = true;
	}

	return g_save.status;
}

int KYTY_SYSV_ABI SaveDataDialogGetResult(void* result) {
	PRINT_NAME();
	std::scoped_lock lock(g_dialog_mutex);

	if (result == nullptr) {
		return SAVE_DATA_DIALOG_ERROR_PARAM_INVALID;
	}
	auto* r      = static_cast<SaveDataDialogResult*>(result);
	r->mode      = g_save_mode;
	r->result    = g_save.answer.result;
	r->button_id = g_save.answer.button_id;
	r->pad0      = 0;
	r->param     = nullptr;
	r->user_data = g_save_user_data;
	std::memset(r->reserved, 0, sizeof(r->reserved));
	// An empty directory selects a new save. Clear the caller's output too,
	// otherwise it can retain a directory from a previous dialog result.
	if (r->dir_name != nullptr) {
		std::snprintf(static_cast<SaveDataDirName*>(r->dir_name)->data,
		              sizeof(SaveDataDirName::data), "%s", g_save.answer.dir_name.c_str());
	}

	return IsVisible(g_save) ? DIALOG_ERROR_NOT_FINISHED : OK;
}

int KYTY_SYSV_ABI SaveDataDialogOpen(const void* param) {
	PRINT_NAME();

	if (param == nullptr) {
		return SAVE_DATA_DIALOG_ERROR_PARAM_INVALID;
	}
	const auto* p = static_cast<const SaveDataDialogParam*>(param);
	LOGF("\t size           = %d\n"
	     "\t mode           = %d\n"
	     "\t disp_type      = %d\n"
	     "\t items          = 0x%016" PRIx64 "\n"
	     "\t user_msg_param = 0x%016" PRIx64 "\n"
	     "\t sys_msg_param  = 0x%016" PRIx64 "\n"
	     "\t prog_bar_param = 0x%016" PRIx64 "\n"
	     "\t user_data      = 0x%016" PRIx64 "\n",
	     p->size, p->mode, p->disp_type, reinterpret_cast<uint64_t>(p->items),
	     reinterpret_cast<uint64_t>(p->user_msg_param),
	     reinterpret_cast<uint64_t>(p->sys_msg_param),
	     reinterpret_cast<uint64_t>(p->prog_bar_param), reinterpret_cast<uint64_t>(p->user_data));

	std::shared_ptr<const Content> content;
	// Until the player answers.
	Choice answer {.result = DIALOG_RESULT_USER_CANCELED};
	if (const bool bar = p->mode == SAVE_MODE_PROGRESS_BAR; bar || AutoAnswer()) {
		answer = {.dir_name  = AutoDirName(static_cast<const SaveDataDialogItems*>(p->items)),
		          .button_id = p->mode == SAVE_MODE_LIST ? DIALOG_BUTTON_INVALID : DIALOG_BUTTON_1};
		if (!bar) {
			Log::WriteToConsoleAndLog("Save data dialog: automatic answer \"OK\", save \"" +
			                          answer.dir_name + "\" (KYTY_DIALOG_AUTO_ANSWER)\n");
		}
	} else if (content = MakeContent(*p); content == nullptr) {
		Log::WriteToConsoleAndLog("Save data dialog: unknown request (mode " +
		                          std::to_string(p->mode) + "), answered \"cancelled\"\n");
	}

	std::unique_lock lock(g_dialog_mutex);
	g_save_mode      = p->mode;
	g_save_user_data = p->user_data;
	std::fill(std::begin(g_save_progress_bar), std::end(g_save_progress_bar), 0u);
	g_save_running_polled = false;
	g_save.answer         = std::move(answer);
	g_save.content        = std::move(content);
	const bool hidden     = g_save.content == nullptr;
	SetDialogStatus(g_save, SAVE_STATUS_RUNNING, lock, hidden);

	return OK;
}

int KYTY_SYSV_ABI SaveDataDialogClose(const void* close_param) {
	PRINT_NAME();

	LOGF("\t close_param = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(close_param));

	std::unique_lock lock(g_dialog_mutex);
	// Closed by the title before the player answered: the answer stays "cancelled", except for a
	// message without a button, which is made to be closed that way.
	if (IsVisible(g_save) && g_save.content->choices.empty()) {
		g_save.answer.result = DIALOG_RESULT_OK;
	}
	g_save_running_polled = false;
	SetDialogStatus(g_save, SAVE_STATUS_FINISHED, lock);

	return OK;
}

int KYTY_SYSV_ABI SaveDataDialogIsReadyToDisplay() {
	PRINT_NAME();

	return 1;
}

int KYTY_SYSV_ABI SaveDataDialogTerminate() {
	PRINT_NAME();

	ResetSaveDialog(SAVE_STATUS_NONE);

	return 0;
}

int KYTY_SYSV_ABI SaveDataDialogProgressBarInc(int target, uint32_t delta) {
	PRINT_NAME();

	LOGF("\t target = %d\n"
	     "\t delta  = %u\n",
	     target, delta);

	if (target < 0 || static_cast<size_t>(target) >= MAX_PROGRESS_BAR_TARGETS) {
		return SAVE_DATA_DIALOG_ERROR_PARAM_INVALID;
	}
	std::scoped_lock lock(g_dialog_mutex);
	const uint64_t next         = uint64_t {g_save_progress_bar[target]} + delta;
	g_save_progress_bar[target] = static_cast<uint32_t>(std::min<uint64_t>(next, 100u));

	return OK;
}

int KYTY_SYSV_ABI SaveDataDialogProgressBarSetValue(int target, uint32_t rate) {
	PRINT_NAME();

	LOGF("\t target = %d\n"
	     "\t rate   = %u\n",
	     target, rate);

	if (target < 0 || static_cast<size_t>(target) >= MAX_PROGRESS_BAR_TARGETS) {
		return SAVE_DATA_DIALOG_ERROR_PARAM_INVALID;
	}
	std::scoped_lock lock(g_dialog_mutex);
	g_save_progress_bar[target] = std::min(rate, 100u);

	return OK;
}

uint32_t SaveDataDialogGetProgressBarValue(int target) {
	if (target < 0 || static_cast<size_t>(target) >= MAX_PROGRESS_BAR_TARGETS) {
		return 0;
	}
	std::scoped_lock lock(g_dialog_mutex);
	return g_save_progress_bar[target];
}

} // namespace SaveDataDialog

namespace MsgDialog {

LIB_NAME("MsgDialog.native", "MsgDialog");

constexpr int STATUS_NONE        = 0;
constexpr int STATUS_INITIALIZED = 1;
constexpr int MODE_USER_MSG      = 1;
constexpr int MODE_PROGRESS_BAR  = 2;
constexpr int MODE_SYSTEM_MSG    = 3;

struct MsgDialogParam {
	uint8_t  base_param[48];
	uint64_t size;
	int32_t  mode;
	uint32_t pad0;
	void*    user_msg_param;
	void*    prog_bar_param;
	void*    sys_msg_param;
	int32_t  user_id;
	uint8_t  reserved[40];
	uint32_t pad1;
};

struct MsgDialogButtonsParam {
	const char* msg1;
	const char* msg2;
	uint8_t     reserved[32];
};

static_assert(sizeof(MsgDialogButtonsParam) == 48);

struct MsgDialogUserMessageParam {
	int32_t                      button_type;
	uint32_t                     pad;
	const char*                  msg;
	const MsgDialogButtonsParam* buttons_param;
	uint8_t                      reserved[24];
};

static_assert(sizeof(MsgDialogUserMessageParam) == 48);

struct MsgDialogSystemMessageParam {
	int32_t type;
	uint8_t reserved[32];
};

struct MsgDialogResult {
	int32_t mode;
	int32_t result;
	int32_t button_id;
	uint8_t reserved[32];
};

static int g_mode = 0; // guarded by g_dialog_mutex

static void SetStatus(int status) {
	std::unique_lock lock(g_dialog_mutex);
	g_mode = 0;
	SetDialogStatus(g_message, status, lock);
}

int KYTY_SYSV_ABI MsgDialogInitialize() {
	PRINT_NAME();

	SetStatus(STATUS_INITIALIZED);

	return OK;
}

std::string UserMessageText(const void* param) {
	const auto* p = static_cast<const MsgDialogParam*>(param);
	if (p == nullptr || p->mode != MODE_USER_MSG || p->user_msg_param == nullptr) {
		return {};
	}
	const auto* user = static_cast<const MsgDialogUserMessageParam*>(p->user_msg_param);
	return user->msg != nullptr ? std::string(user->msg) : std::string();
}

static const char* SystemMessageText(int32_t type) {
	switch (type) {
		case 0: return "There is no content in the store yet.";
		case 1: return "Chat is restricted for this account.";
		case 2: return "User-generated content is restricted for this account.";
		case 4: return "The camera is not connected.";
		case 5: return "Your profile picture and name are not shared.";
		default: return nullptr;
	}
}

// What the player sees, or null when the request cannot be shown.
static std::shared_ptr<const Content> MakeContent(const MsgDialogParam& param) {
	auto content   = std::make_shared<Content>();
	content->title = "Message";
	if (param.mode == MODE_USER_MSG && param.user_msg_param != nullptr) {
		const auto* user    = static_cast<const MsgDialogUserMessageParam*>(param.user_msg_param);
		const auto* buttons = user->buttons_param;
		const auto  type    = static_cast<ButtonType>(user->button_type);
		const bool  custom  = type == ButtonType::TwoButtons && buttons != nullptr;
		content->text       = UserMessageText(&param);
		AddButtons(*content, type, custom ? buttons->msg1 : nullptr,
		           custom ? buttons->msg2 : nullptr);
		return content;
	}
	if (param.mode == MODE_SYSTEM_MSG && param.sys_msg_param != nullptr) {
		const auto type =
		    static_cast<const MsgDialogSystemMessageParam*>(param.sys_msg_param)->type;
		if (const auto* text = SystemMessageText(type); text != nullptr) {
			content->text = text;
			AddButtons(*content, ButtonType::Ok);
			return content;
		}
	}
	return nullptr;
}

int KYTY_SYSV_ABI MsgDialogOpen(const void* param) {
	PRINT_NAME();

	const auto*                    p         = static_cast<const MsgDialogParam*>(param);
	const bool                     automatic = AutoAnswer();
	std::shared_ptr<const Content> content;
	if (p != nullptr) {
		LOGF("\t size           = 0x%016" PRIx64 "\n"
		     "\t mode           = %d\n"
		     "\t user_msg_param = 0x%016" PRIx64 "\n"
		     "\t prog_bar_param = 0x%016" PRIx64 "\n"
		     "\t sys_msg_param  = 0x%016" PRIx64 "\n"
		     "\t user_id        = %d\n",
		     p->size, p->mode, reinterpret_cast<uint64_t>(p->user_msg_param),
		     reinterpret_cast<uint64_t>(p->prog_bar_param),
		     reinterpret_cast<uint64_t>(p->sys_msg_param), p->user_id);
		if (p->mode != MODE_PROGRESS_BAR) {
			content = MakeContent(*p);
			if (content != nullptr && !content->text.empty()) {
				Log::WriteToConsoleAndLog("Message dialog: " + content->text + "\n");
			}
			if (automatic) {
				content = nullptr;
				Log::WriteToConsoleAndLog("Message dialog: automatic answer \"OK\", first button "
				                          "(KYTY_DIALOG_AUTO_ANSWER)\n");
			} else if (content == nullptr) {
				Log::WriteToConsoleAndLog("Message dialog: unknown request (mode " +
				                          std::to_string(p->mode) + "), answered \"cancelled\"\n");
			}
		}
	}

	std::unique_lock lock(g_dialog_mutex);
	g_mode            = p != nullptr ? p->mode : 0;
	const bool bar    = g_mode == MODE_PROGRESS_BAR;
	g_message.content = std::move(content);
	// Until the player answers. A progress bar has no window and keeps its fixed answer.
	g_message.answer   = bar || automatic ? Choice {.button_id = DIALOG_BUTTON_1}
	                                      : Choice {.result = DIALOG_RESULT_USER_CANCELED};
	const bool running = bar || g_message.content != nullptr;
	SetDialogStatus(g_message, running ? DIALOG_STATUS_RUNNING : DIALOG_STATUS_FINISHED, lock, bar);

	return OK;
}

int KYTY_SYSV_ABI MsgDialogUpdateStatus() {
	PRINT_NAME();

	std::scoped_lock lock(g_dialog_mutex);
	return g_message.status;
}

int KYTY_SYSV_ABI MsgDialogGetStatus() {
	PRINT_NAME();

	std::scoped_lock lock(g_dialog_mutex);
	return g_message.status;
}

int KYTY_SYSV_ABI MsgDialogGetResult(void* result) {
	PRINT_NAME();

	std::scoped_lock lock(g_dialog_mutex);
	if (result != nullptr) {
		auto* r      = static_cast<MsgDialogResult*>(result);
		r->mode      = g_mode;
		r->result    = g_message.answer.result;
		r->button_id = g_message.answer.button_id;
	}

	return IsVisible(g_message) ? DIALOG_ERROR_NOT_FINISHED : OK;
}

int KYTY_SYSV_ABI MsgDialogTerminate() {
	PRINT_NAME();

	SetStatus(STATUS_NONE);

	return OK;
}

int KYTY_SYSV_ABI MsgDialogClose() {
	PRINT_NAME();

	std::unique_lock lock(g_dialog_mutex);
	if (IsVisible(g_message)) {
		g_message.answer = {.result = DIALOG_RESULT_OK}; // Closed by the title: no button chosen.
	}
	SetDialogStatus(g_message, DIALOG_STATUS_FINISHED, lock);

	return OK;
}

int KYTY_SYSV_ABI MsgDialogProgressBarInc(int target, uint32_t delta) {
	PRINT_NAME();

	LOGF("\t target = %d\n"
	     "\t delta  = %u\n",
	     target, delta);

	return OK;
}

int KYTY_SYSV_ABI MsgDialogProgressBarSetValue(int target, uint32_t rate) {
	PRINT_NAME();

	LOGF("\t target = %d\n"
	     "\t rate   = %u\n",
	     target, rate);

	return OK;
}

int KYTY_SYSV_ABI MsgDialogProgressBarSetMsg(int target, const char* msg) {
	PRINT_NAME();

	LOGF("\t target = %d\n"
	     "\t msg    = 0x%016" PRIx64 "\n",
	     target, reinterpret_cast<uint64_t>(msg));

	return OK;
}

} // namespace MsgDialog

namespace ErrorDialog {

LIB_NAME("ErrorDialog", "ErrorDialog");

constexpr int STATUS_NONE        = 0;
constexpr int STATUS_INITIALIZED = 1;
constexpr int STATUS_RUNNING     = 2;
constexpr int STATUS_FINISHED    = 3;

constexpr int ERROR_NOT_INITIALIZED     = static_cast<int>(0x80ed0001);
constexpr int ERROR_ALREADY_INITIALIZED = static_cast<int>(0x80ed0002);
constexpr int ERROR_PARAM_INVALID       = static_cast<int>(0x80ed0003);
constexpr int ERROR_INVALID_STATE       = static_cast<int>(0x80ed0005);

struct ErrorDialogParam {
	int32_t size;
	int32_t error_code;
	int32_t user_id;
	int32_t reserved;
};

static_assert(sizeof(ErrorDialogParam) == 16);

int KYTY_SYSV_ABI ErrorDialogInitialize() {
	PRINT_NAME();

	std::scoped_lock lock(g_dialog_mutex);
	if (g_error.status != STATUS_NONE) {
		return ERROR_ALREADY_INITIALIZED;
	}

	g_error.status = STATUS_INITIALIZED;

	return OK;
}

int KYTY_SYSV_ABI ErrorDialogOpen(const void* param) {
	PRINT_NAME();

	std::unique_lock lock(g_dialog_mutex);
	if (g_error.status != STATUS_INITIALIZED && g_error.status != STATUS_FINISHED) {
		return ERROR_INVALID_STATE;
	}
	if (param == nullptr) {
		return ERROR_PARAM_INVALID;
	}

	const auto* p = static_cast<const ErrorDialogParam*>(param);
	if (p->size != sizeof(ErrorDialogParam)) {
		return ERROR_PARAM_INVALID;
	}

	LOGF("\t size       = %d\n"
	     "\t error_code = 0x%08" PRIx32 "\n"
	     "\t user_id    = %d\n",
	     p->size, static_cast<uint32_t>(p->error_code), p->user_id);

	g_error_code = p->error_code;
	SetDialogStatus(g_error, STATUS_RUNNING, lock);

	return OK;
}

int KYTY_SYSV_ABI ErrorDialogClose() {
	PRINT_NAME();

	std::unique_lock lock(g_dialog_mutex);
	if (g_error.status != STATUS_RUNNING) {
		return ERROR_INVALID_STATE;
	}

	SetDialogStatus(g_error, STATUS_FINISHED, lock);

	return OK;
}

int KYTY_SYSV_ABI ErrorDialogTerminate() {
	PRINT_NAME();

	std::unique_lock lock(g_dialog_mutex);
	if (g_error.status == STATUS_NONE) {
		return ERROR_NOT_INITIALIZED;
	}

	SetDialogStatus(g_error, STATUS_NONE, lock);

	return OK;
}

int KYTY_SYSV_ABI ErrorDialogUpdateStatus() {
	PRINT_NAME();

	std::scoped_lock lock(g_dialog_mutex);
	return g_error.status;
}

int KYTY_SYSV_ABI ErrorDialogGetStatus() {
	PRINT_NAME();

	std::scoped_lock lock(g_dialog_mutex);
	return g_error.status;
}

} // namespace ErrorDialog

} // namespace Libs::Dialog
