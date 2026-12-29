// Draws the system dialogs with the real overlay on an offscreen image, drives them with the SDL
// events of a controller and a keyboard, and checks the answer the title gets.
// "--images FOLDER" also writes a PNG of every window.

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/systemOverlay.h"
#include "libs/dialog.h"
#include "libs/saveDataMemoryTypes.h"

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <SDL3/SDL.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace Libs::Graphics;

namespace {

namespace Msg  = Libs::Dialog::MsgDialog;
namespace Save = Libs::Dialog::SaveDataDialog;
namespace Host = Libs::Dialog::SystemDialog;

constexpr int      SKIPPED = 77;
constexpr uint32_t WIDTH   = 1280;
constexpr uint32_t HEIGHT  = 720;
constexpr auto     FORMAT  = vk::Format::eR8G8B8A8Unorm;

int g_failures = 0;

void Check(bool ok, const std::string& what) {
	if (!ok) {
		std::fprintf(stderr, "SystemDialogOverlayTests: FAILED: %s\n", what.c_str());
		g_failures++;
	}
}

// The smallest device the overlay can draw with.
struct Device {
	GraphicContext    context;
	vk::Image         image;
	vk::DeviceMemory  image_memory;
	vk::ImageView     view;
	vk::Buffer        buffer;
	vk::DeviceMemory  buffer_memory;
	const uint8_t*    pixels = nullptr;
	vk::CommandPool   pool;
	vk::CommandBuffer command;

	bool Create() {
		static vk::detail::DynamicLoader loader;
		const auto                       get_instance_proc_addr =
		    loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
		if (get_instance_proc_addr == nullptr) {
			return false;
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(get_instance_proc_addr);
		vk::ApplicationInfo app {};
		app.apiVersion = VK_API_VERSION_1_3;
		vk::InstanceCreateInfo instance_info {};
		instance_info.pApplicationInfo = &app;
		// Nothing is presented, but ImGui loads the functions of the surface and the swapchain.
		const char* surface                   = VK_KHR_SURFACE_EXTENSION_NAME;
		instance_info.enabledExtensionCount   = 1;
		instance_info.ppEnabledExtensionNames = &surface;
		if (vk::createInstance(&instance_info, nullptr, &context.instance) !=
		    vk::Result::eSuccess) {
			return false;
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(context.instance);
		return PickDevice() && CreateTargets();
	}

	bool PickDevice() {
		uint32_t count = 0;
		(void)context.instance.enumeratePhysicalDevices(&count, nullptr);
		std::vector<vk::PhysicalDevice> devices(count);
		(void)context.instance.enumeratePhysicalDevices(&count, devices.data());
		for (const auto candidate: devices) {
			vk::PhysicalDeviceProperties properties {};
			candidate.getProperties(&properties);
			uint32_t family_count = 0;
			candidate.getQueueFamilyProperties(&family_count, nullptr);
			std::vector<vk::QueueFamilyProperties> families(family_count);
			candidate.getQueueFamilyProperties(&family_count, families.data());
			for (uint32_t i = 0; i < family_count; i++) {
				if (properties.apiVersion >= VK_API_VERSION_1_3 &&
				    (families[i].queueFlags & vk::QueueFlagBits::eGraphics)) {
					context.physical_device = candidate;
					context.queue_family    = i;
					return CreateDevice();
				}
			}
		}
		return false;
	}

	bool CreateDevice() {
		const float               priority = 1.0f;
		vk::DeviceQueueCreateInfo queue_info {};
		queue_info.queueFamilyIndex = context.queue_family;
		queue_info.queueCount       = 1;
		queue_info.pQueuePriorities = &priority;
		vk::PhysicalDeviceVulkan13Features features {};
		features.dynamicRendering = VK_TRUE;
		vk::DeviceCreateInfo info {};
		info.pNext                   = &features;
		info.queueCreateInfoCount    = 1;
		info.pQueueCreateInfos       = &queue_info;
		const char* swapchain        = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
		info.enabledExtensionCount   = 1;
		info.ppEnabledExtensionNames = &swapchain;
		if (context.physical_device.createDevice(&info, nullptr, &context.device) !=
		    vk::Result::eSuccess) {
			return false;
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(context.device);
		context.device.getQueue(context.queue_family, 0, &context.queue);
		return true;
	}

	vk::DeviceMemory Allocate(const vk::MemoryRequirements& needs, vk::MemoryPropertyFlags flags) {
		vk::PhysicalDeviceMemoryProperties memory {};
		context.physical_device.getMemoryProperties(&memory);
		vk::MemoryAllocateInfo info {};
		info.allocationSize = needs.size;
		while (info.memoryTypeIndex < memory.memoryTypeCount &&
		       ((needs.memoryTypeBits & (1u << info.memoryTypeIndex)) == 0 ||
		        (memory.memoryTypes[info.memoryTypeIndex].propertyFlags & flags) != flags)) {
			info.memoryTypeIndex++;
		}
		vk::DeviceMemory result;
		RequireVulkanSuccess(context.device.allocateMemory(&info, nullptr, &result), "memory");
		return result;
	}

	bool CreateTargets() {
		const auto          device = context.device;
		vk::ImageCreateInfo image_info {};
		image_info.imageType   = vk::ImageType::e2D;
		image_info.format      = FORMAT;
		image_info.extent      = vk::Extent3D {WIDTH, HEIGHT, 1};
		image_info.mipLevels   = 1;
		image_info.arrayLayers = 1;
		image_info.usage =
		    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc;
		RequireVulkanSuccess(device.createImage(&image_info, nullptr, &image), "image");
		vk::MemoryRequirements needs {};
		device.getImageMemoryRequirements(image, &needs);
		image_memory = Allocate(needs, vk::MemoryPropertyFlagBits::eDeviceLocal);
		RequireVulkanSuccess(device.bindImageMemory(image, image_memory, 0), "bind image");
		vk::ImageViewCreateInfo view_info {};
		view_info.image            = image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = FORMAT;
		view_info.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view_info, nullptr, &view), "view");

		vk::BufferCreateInfo buffer_info {};
		buffer_info.size  = vk::DeviceSize {WIDTH} * HEIGHT * 4;
		buffer_info.usage = vk::BufferUsageFlagBits::eTransferDst;
		RequireVulkanSuccess(device.createBuffer(&buffer_info, nullptr, &buffer), "buffer");
		device.getBufferMemoryRequirements(buffer, &needs);
		buffer_memory = Allocate(needs, vk::MemoryPropertyFlagBits::eHostVisible |
		                                    vk::MemoryPropertyFlagBits::eHostCoherent);
		RequireVulkanSuccess(device.bindBufferMemory(buffer, buffer_memory, 0), "bind buffer");
		void* mapped = nullptr;
		RequireVulkanSuccess(device.mapMemory(buffer_memory, 0, buffer_info.size, {}, &mapped),
		                     "map");
		pixels = static_cast<const uint8_t*>(mapped);

		vk::CommandPoolCreateInfo pool_info {};
		pool_info.queueFamilyIndex = context.queue_family;
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
		RequireVulkanSuccess(device.createCommandPool(&pool_info, nullptr, &pool), "pool");
		vk::CommandBufferAllocateInfo allocate {};
		allocate.commandPool        = pool;
		allocate.commandBufferCount = 1;
		RequireVulkanSuccess(device.allocateCommandBuffers(&allocate, &command), "command");
		return true;
	}

	void Barrier(vk::ImageLayout from, vk::ImageLayout to) {
		vk::ImageMemoryBarrier barrier {};
		barrier.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
		barrier.oldLayout     = from;
		barrier.newLayout     = to;
		barrier.image         = image;
		barrier.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
		                        vk::PipelineStageFlagBits::eAllCommands, {}, 0, nullptr, 0, nullptr,
		                        1, &barrier);
	}

	// One frame over a plain green picture that stands for the title.
	void Draw(SystemOverlay& overlay) {
		vk::CommandBufferBeginInfo begin {};
		RequireVulkanSuccess(command.begin(&begin), "begin");
		Barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
		vk::RenderingAttachmentInfo color {};
		color.imageView   = view;
		color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
		color.loadOp      = vk::AttachmentLoadOp::eClear;
		color.storeOp     = vk::AttachmentStoreOp::eStore;
		color.clearValue.color.setFloat32({0.2f, 0.5f, 0.3f, 1.0f});
		vk::RenderingInfo rendering {};
		rendering.renderArea.extent    = vk::Extent2D {WIDTH, HEIGHT};
		rendering.layerCount           = 1;
		rendering.colorAttachmentCount = 1;
		rendering.pColorAttachments    = &color;
		command.beginRendering(&rendering);
		command.endRendering();
		if (overlay.PrepareFrame({WIDTH, HEIGHT}, FORMAT, 2)) {
			overlay.Record(command, view);
		}
		Barrier(vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eTransferSrcOptimal);
		vk::BufferImageCopy copy {};
		copy.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		copy.imageExtent      = vk::Extent3D {WIDTH, HEIGHT, 1};
		command.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, buffer, 1, &copy);
		RequireVulkanSuccess(command.end(), "end");
		vk::SubmitInfo submit {};
		submit.commandBufferCount = 1;
		submit.pCommandBuffers    = &command;
		RequireVulkanSuccess(context.queue.submit(1, &submit, nullptr), "submit");
		RequireVulkanSuccess(context.queue.waitIdle(), "wait");
	}
};

class Screen {
public:
	Screen(Device& device, std::string images): m_device(device), m_images(std::move(images)) {}

	// Draws until the window is laid out, or gone. A change of window reaches the input side as an
	// SDL event, before a frame or because of it.
	void Settle() {
		for (int frame = 0; frame < 4; frame++) {
			DeliverEvents();
			m_device.Draw(m_overlay);
		}
		DeliverEvents();
	}

	void Save(const std::string& name) {
		if (!m_images.empty()) {
			const auto path = m_images + "/" + name + ".png";
			Check(stbi_write_png(path.c_str(), WIDTH, HEIGHT, 4, m_device.pixels, WIDTH * 4) != 0,
			      path);
		}
	}

	// The pixel is the title's picture, neither darkened nor covered.
	[[nodiscard]] bool TitleVisibleAt(uint32_t x, uint32_t y) const {
		const uint8_t* pixel = m_device.pixels + (size_t {y} * WIDTH + x) * 4;
		return pixel[0] == 51 && pixel[1] >= 127 && pixel[1] <= 128;
	}

	void Release() { m_overlay.ReleaseVulkan(); }

	static void DeliverEvents() {
		SDL_Event event;
		while (SDL_PollEvent(&event)) {
			(void)ProcessSystemOverlayInput(event);
		}
	}

private:
	Device&       m_device;
	std::string   m_images;
	SystemOverlay m_overlay {m_device.context};
};

// True when the window kept the event from the title.
bool Pad(SDL_GamepadButton button, bool down) {
	SDL_Event event {};
	event.type           = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
	event.gbutton.button = static_cast<uint8_t>(button);
	event.gbutton.down   = down;
	return ProcessSystemOverlayInput(event);
}

bool Key(SDL_Keycode key, bool down, bool repeat = false) {
	SDL_Event event {};
	event.type       = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
	event.key.key    = key;
	event.key.down   = down;
	event.key.repeat = repeat;
	return ProcessSystemOverlayInput(event);
}

bool Stick(SDL_GamepadAxis axis, int16_t value) {
	SDL_Event event {};
	event.type        = SDL_EVENT_GAMEPAD_AXIS_MOTION;
	event.gaxis.axis  = static_cast<uint8_t>(axis);
	event.gaxis.value = value;
	return ProcessSystemOverlayInput(event);
}

bool Tap(SDL_GamepadButton button) {
	const bool down = Pad(button, true);
	return Pad(button, false) && down;
}

bool Tap(SDL_Keycode key) {
	const bool down = Key(key, true);
	return Key(key, false) && down;
}

struct MsgButtons {
	const char* first;
	const char* second;
	uint8_t     reserved[32];
};

struct MsgUserMessage {
	int32_t           button_type;
	uint32_t          pad;
	const char*       msg;
	const MsgButtons* buttons;
	uint8_t           reserved[24];
};

struct MsgParam {
	uint8_t               base[48];
	uint64_t              size;
	int32_t               mode;
	uint32_t              pad0;
	const MsgUserMessage* user_message;
	void*                 progress_bar;
	const void*           system_message;
	int32_t               user_id;
	uint8_t               reserved[40];
	uint32_t              pad1;
};

struct MsgResult {
	int32_t mode      = -1;
	int32_t result    = -1;
	int32_t button_id = -1;
	uint8_t reserved[32] {};
};

void OpenMessage(int button_type, const char* text, const MsgButtons* buttons = nullptr) {
	MsgUserMessage user {};
	user.button_type = button_type;
	user.msg         = text;
	user.buttons     = buttons;
	MsgParam param {};
	param.size         = sizeof(param);
	param.mode         = 1;
	param.user_message = &user;
	Check(Msg::MsgDialogOpen(&param) == 0, "open message");
}

void CheckMessage(int status, int result, int button, const std::string& what) {
	MsgResult out;
	(void)Msg::MsgDialogGetResult(&out);
	Check(Msg::MsgDialogUpdateStatus() == status && out.result == result && out.button_id == button,
	      what + ": status " + std::to_string(Msg::MsgDialogUpdateStatus()) + " result " +
	          std::to_string(out.result) + " button " + std::to_string(out.button_id));
}

void TestMessages(Screen& screen) {
	Check(Msg::MsgDialogInitialize() == 0, "initialize messages");
	screen.Settle();
	Check(screen.TitleVisibleAt(5, 5), "no window: the title is visible");
	Check(!Tap(SDL_GAMEPAD_BUTTON_SOUTH) && !Tap(SDLK_RETURN),
	      "no window: input goes to the title");

	OpenMessage(0, "The level could not be downloaded.\nPlease try again later.");
	screen.Settle();
	screen.Save("message-ok");
	Check(!screen.TitleVisibleAt(5, 5), "a window darkens the title");
	Check(Tap(SDL_GAMEPAD_BUTTON_EAST) && Tap(SDL_GAMEPAD_BUTTON_NORTH) && Tap(SDLK_J),
	      "a window keeps every button and key from the title");
	screen.Settle();
	CheckMessage(2, 1, 0, "Circle does not answer a message without Cancel");
	Check(Tap(SDL_GAMEPAD_BUTTON_SOUTH), "Cross is kept from the title");
	screen.Settle();
	CheckMessage(3, 0, 1, "Cross answers OK");
	Check(screen.TitleVisibleAt(5, 5), "the window is gone after the answer");
	Check(!Tap(SDL_GAMEPAD_BUTTON_SOUTH) && !Tap(SDLK_RETURN),
	      "input goes back to the title after the answer");

	OpenMessage(1, "Do you want to delete this level?");
	screen.Settle();
	screen.Save("message-yes-no");
	Tap(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
	screen.Settle();
	screen.Save("message-yes-no-second");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckMessage(3, 0, 2, "Right, Cross answers No");

	// The next window must start on its own button, whatever was selected before.
	OpenMessage(1, "Do you want to delete this level?");
	screen.Settle();
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	Tap(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
	screen.Settle();
	CheckMessage(3, 0, 1, "a direction after Cross in the same frame changes nothing");

	OpenMessage(7, "Do you want to overwrite this level?");
	screen.Settle();
	screen.Save("message-yes-no-focus-no");
	Key(SDLK_RETURN, true, true);
	screen.Settle();
	CheckMessage(2, 1, 0, "a key held since before the window is not an answer");
	Tap(SDLK_RETURN);
	screen.Settle();
	CheckMessage(3, 0, 2, "Enter answers the button that has the focus");

	OpenMessage(8, "Quit without saving?");
	screen.Settle();
	screen.Save("message-ok-cancel-focus-cancel");
	Tap(SDLK_LEFT);
	Tap(SDLK_RETURN);
	screen.Settle();
	CheckMessage(3, 0, 1, "Left, Enter in one frame answers OK");

	OpenMessage(3, "Connect to the server?");
	screen.Settle();
	Tap(SDLK_ESCAPE);
	screen.Settle();
	CheckMessage(3, 1, 0, "Escape cancels");
	OpenMessage(6, "Looking for players...");
	screen.Settle();
	screen.Save("message-wait-cancel");
	Tap(SDL_GAMEPAD_BUTTON_EAST);
	screen.Settle();
	CheckMessage(3, 1, 0, "Circle cancels");

	OpenMessage(1, "Replace the save?");
	Screen::DeliverEvents();
	Check(Tap(SDL_GAMEPAD_BUTTON_SOUTH) && Tap(SDLK_RETURN),
	      "input is kept from the title before the first frame of the window");
	screen.Settle();
	CheckMessage(2, 1, 0, "a press before the window is drawn is not an answer");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckMessage(3, 0, 1, "the same press answers once the window is drawn");

	const MsgButtons buttons {.first = "Keep my changes", .second = "Discard ##2", .reserved = {}};
	OpenMessage(9, "The level was edited on another console.", &buttons);
	screen.Settle();
	screen.Save("message-two-buttons");
	Stick(SDL_GAMEPAD_AXIS_LEFTX, 30000);
	Stick(SDL_GAMEPAD_AXIS_LEFTY, 20000);
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckMessage(3, 0, 2, "the stick moves to the second button");
	Stick(SDL_GAMEPAD_AXIS_LEFTX, 0);
	const MsgButtons long_buttons {.first    = "Keep the version that is stored on this console",
	                               .second   = "Replace it with the version of the other console",
	                               .reserved = {}};
	OpenMessage(9, "The level was edited on another console.", &long_buttons);
	screen.Settle();
	screen.Save("message-two-long-buttons");
	Check(Msg::MsgDialogClose() == 0, "close long buttons");

	OpenMessage(2, "Saving. Do not turn off the console.");
	screen.Settle();
	screen.Save("message-no-button");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	Tap(SDL_GAMEPAD_BUTTON_EAST);
	Tap(SDLK_RETURN);
	Tap(SDLK_ESCAPE);
	screen.Settle();
	CheckMessage(2, 1, 0, "a message without a button stays");
	Check(Msg::MsgDialogClose() == 0, "close message");
	screen.Settle();
	CheckMessage(3, 0, 0, "the title closed the message");
	Check(screen.TitleVisibleAt(5, 5), "the window is gone after the title closed it");

	std::string text;
	for (int line = 1; line <= 60; line++) {
		text += "Line " + std::to_string(line) + " of a long license text.\n";
	}
	OpenMessage(0, text.c_str());
	screen.Settle();
	screen.Save("message-long");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckMessage(3, 0, 1, "long message");

	MsgParam progress {};
	progress.size = sizeof(progress);
	progress.mode = 2;
	Check(Msg::MsgDialogOpen(&progress) == 0, "open progress bar");
	screen.Settle();
	Check(screen.TitleVisibleAt(5, 5) && !Tap(SDL_GAMEPAD_BUTTON_SOUTH),
	      "a progress bar has no window and keeps nothing from the title");
	CheckMessage(2, 0, 1, "progress bar");
	Check(Msg::MsgDialogTerminate() == 0, "terminate messages");
}

struct SaveNewItem {
	const char* title;
	const void* icon;
	size_t      icon_size;
	uint8_t     reserved[32];
};

struct SaveItems {
	int32_t                                   user_id;
	uint32_t                                  pad0;
	const Libs::SaveData::SceSaveDataTitleId* title_id;
	const Libs::SaveData::SceSaveDataDirName* dir_names;
	uint32_t                                  dir_names_num;
	uint32_t                                  pad1;
	const SaveNewItem*                        new_item;
	int32_t                                   focus_pos;
	uint32_t                                  pad2;
	const Libs::SaveData::SceSaveDataDirName* focus_dir_name;
	int32_t                                   item_style;
	uint8_t                                   reserved[36];
};

struct SaveSystemMessage {
	int32_t  type;
	uint32_t pad;
	uint64_t value;
	uint8_t  reserved[32];
};

struct SaveParam {
	uint8_t                  base[48];
	int32_t                  size;
	int32_t                  mode;
	int32_t                  display_type;
	uint32_t                 pad0;
	void*                    animation;
	const SaveItems*         items;
	void*                    user_message;
	const SaveSystemMessage* system_message;
	void*                    error_code;
	void*                    progress_bar;
	void*                    user_data;
	void*                    option;
	void*                    wizard;
	uint8_t                  reserved[16];
};

struct SaveResult {
	int32_t                             mode;
	int32_t                             result;
	int32_t                             button_id;
	uint32_t                            pad0;
	Libs::SaveData::SceSaveDataDirName* dir_name;
	void*                               param;
	void*                               user_data;
	uint8_t                             reserved[32];
};

void CheckSave(int status, int result, int button, const char* dir, const std::string& what) {
	Libs::SaveData::SceSaveDataDirName name {};
	SaveResult                         out {};
	out.dir_name = &name;
	(void)Save::SaveDataDialogGetResult(&out);
	Check(Save::SaveDataDialogUpdateStatus() == status && out.result == result &&
	          out.button_id == button && std::strcmp(name.data, dir) == 0,
	      what + ": status " + std::to_string(Save::SaveDataDialogGetStatus()) + " result " +
	          std::to_string(out.result) + " button " + std::to_string(out.button_id) + " dir " +
	          name.data);
}

// A save folder as the emulator writes it, below the current folder.
void WriteSave(const char* dir, const char* title, const char* sub_title, const char* detail,
               int age_hours) {
	namespace fs = std::filesystem;
	Libs::SaveData::SaveDataParam param {};
	std::snprintf(param.title, sizeof(param.title), "%s", title);
	std::snprintf(param.sub_title, sizeof(param.sub_title), "%s", sub_title);
	std::snprintf(param.detail, sizeof(param.detail), "%s", detail);
	const auto path = fs::path("_SaveData") / "TEST00000" / dir / "sce_sys" / "param.bin";
	fs::create_directories(path.parent_path());
	{
		std::ofstream file(path, std::ios::binary);
		file.write(reinterpret_cast<const char*>(&param), sizeof(param));
	}
	fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::hours {age_hours});
}

void TestSaveDialogs(Screen& screen) {
	WriteSave("SLOT0", "Autosave", "Chapter 3 - The harbor", "Played 12:40", 5);
	WriteSave("SLOT1", "Slot 1", "Chapter 2 - The forest", "Played 08:15\nDifficulty: hard", 30);
	WriteSave("SLOT2", "Slot 2 \xE2\x80\x93 \xC3\xA9t\xC3\xA9", "Chapter 1", "", 1);
	const Libs::SaveData::SceSaveDataTitleId        title {.data = "TEST00000", .padding = {}};
	std::vector<Libs::SaveData::SceSaveDataDirName> names(4);
	for (int i = 0; i < 4; i++) { // SLOT3 has no folder.
		std::snprintf(names[i].data, sizeof(names[i].data), "SLOT%d", i);
	}
	const SaveNewItem new_item {
	    .title = "New save", .icon = nullptr, .icon_size = 0, .reserved = {}};
	SaveItems items {};
	items.user_id       = 1000;
	items.title_id      = &title;
	items.dir_names     = names.data();
	items.dir_names_num = 4;
	items.new_item      = &new_item;
	SaveParam param {};
	param.size         = sizeof(param);
	param.mode         = 1;
	param.display_type = 1;
	param.items        = &items;
	Check(Save::SaveDataDialogInitialize() == 0, "initialize saves");

	const auto open = [&](const char* image) {
		Check(Save::SaveDataDialogOpen(&param) == 0, "open save dialog");
		screen.Settle();
		screen.Save(image);
	};
	open("save-list-new-save");
	Check(!screen.TitleVisibleAt(5, 5), "the list darkens the title");
	Host::HostSnapshot shown {};
	Check(Host::GetHostSnapshot(&shown) && shown.content->choices.size() == 6 &&
	          shown.content->choices[1].label == "Autosave" &&
	          shown.content->choices[1].details.starts_with(
	              "Chapter 3 - The harbor\nPlayed 12:40\n20") &&
	          shown.content->choices[4].label == "SLOT3",
	      "the list shows what the save files say");
	Check(Tap(SDL_GAMEPAD_BUTTON_SOUTH), "Cross is kept from the title");
	screen.Settle();
	CheckSave(3, 0, 0, "", "Cross at once makes a new save");
	Check(screen.TitleVisibleAt(5, 5), "the list is gone after the answer");

	items.focus_pos = 4; // The newest save.
	open("save-list-focus-newest");
	Tap(SDL_GAMEPAD_BUTTON_DPAD_UP);
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckSave(3, 0, 0, "SLOT1", "Up from the newest save");

	param.display_type = 2;
	open("save-list-load");
	Tap(SDLK_ESCAPE);
	screen.Settle();
	CheckSave(3, 1, 0, "", "Escape cancels the list");

	names.resize(40);
	for (int i = 0; i < 40; i++) {
		std::snprintf(names[i].data, sizeof(names[i].data), "SLOT%d", i % 3);
	}
	items.dir_names     = names.data();
	items.dir_names_num = 40;
	items.focus_pos     = 3; // The last save.
	open("save-list-long");
	Pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN, true);
	for (int frame = 0; frame < 5; frame++) {
		screen.Settle();
	}
	Pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN, false);
	screen.Settle();
	screen.Save("save-list-long-cancel");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckSave(3, 1, 0, "", "Down from the last save reaches Cancel and stops there");

	items.dir_names_num = 0;
	items.new_item      = nullptr;
	open("save-list-empty");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckSave(3, 1, 0, "", "an empty list can only be left");

	SaveSystemMessage message {};
	message.type         = 3;
	items.dir_names_num  = 1;
	param.mode           = 3;
	param.display_type   = 1;
	param.system_message = &message;
	open("save-overwrite");
	Tap(SDL_GAMEPAD_BUTTON_SOUTH);
	screen.Settle();
	CheckSave(3, 0, 2, "SLOT0", "Cross at once does not overwrite");
	Check(Save::SaveDataDialogTerminate() == 0, "terminate saves");
}

} // namespace

int main(int argc, char** argv) {
	const bool save = argc == 3 && std::strcmp(argv[1], "--images") == 0;
	if (argc != 1 && !save) {
		std::fprintf(stderr, "usage: SystemDialogOverlayTests [--images FOLDER]\n");
		return 2;
	}
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	subsystems.Initialize<Log::Lifecycle>();

	SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
	SDL_Window* window = nullptr;
	if (!SDL_Init(SDL_INIT_VIDEO) ||
	    (window = SDL_CreateWindow("tests", WIDTH, HEIGHT, SDL_WINDOW_HIDDEN)) == nullptr) {
		std::fprintf(stderr, "SystemDialogOverlayTests: SDL: %s\n", SDL_GetError());
		return 1;
	}
	static Device device;
	if (!device.Create()) {
		std::puts("SKIPPED: no Vulkan 1.3 device");
		return SKIPPED;
	}
	InitializeSystemOverlayInput(window);
	{
		Screen screen(device, save ? argv[2] : "");
		TestMessages(screen);
		const auto folder =
		    std::filesystem::temp_directory_path() /
		    ("kyty_dialog_" +
		     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		std::filesystem::create_directories(folder);
		const auto before = std::filesystem::current_path();
		std::filesystem::current_path(folder);
		TestSaveDialogs(screen);
		std::filesystem::current_path(before);
		std::filesystem::remove_all(folder);
		screen.Release();
	}
	ShutdownSystemOverlayInput();
	std::printf("SystemDialogOverlayTests: %d failed\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}
