#include "libs/ime.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace Ime = Libs::Ime;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::abort();                                                            \
    }                                                                          \
  } while (false)

namespace {

constexpr uint32_t TextEvent = 1;
constexpr uint32_t CaretEvent = 2;
constexpr uint32_t CaretRight = 2;

std::vector<uint32_t> g_events;

void KYTY_SYSV_ABI Handler(void *, const Ime::Event *event) {
  g_events.push_back(event->id);
  CHECK(event->id != CaretEvent || event->param.caret_move == CaretRight);
}

std::vector<uint32_t> Update() {
  g_events.clear();
  CHECK(Ime::ImeUpdate(Handler) == 0);
  return g_events;
}

} // namespace

int main() {
  alignas(4) static std::array<uint8_t, Ime::WORK_BUFFER_SIZE> work{};
  static std::array<char16_t, 512> text{};
  Ime::Param param{};
  param.user_id = 1000;
  param.input_text_buffer = text.data();
  param.max_text_length = 400;
  param.work = work.data();
  param.handler = Handler;
  CHECK(Ime::ImeOpen(&param, nullptr) == 0);
  Update();
  Ime::HostSnapshot snapshot;
  CHECK(Ime::GetHostSnapshot(&snapshot));
  const auto generation = snapshot.generation;

  CHECK(Ime::HostInsertText(generation, u"K") &&
        Ime::HostInsertText(generation, u"E"));
  CHECK((Update() ==
         std::vector<uint32_t>{TextEvent, CaretEvent, TextEvent, CaretEvent}));
  CHECK(std::u16string(text.data()) == u"KE");

  CHECK(Ime::HostBackspace(generation));
  CHECK(Update() == std::vector<uint32_t>{TextEvent});

  // Longer than the event queue.
  CHECK(Ime::HostInsertText(generation, std::u16string(200, u'x')));
  CHECK(Update().size() == 201);
  CHECK(Ime::GetHostSnapshot(&snapshot) && snapshot.cursor == 201);

  CHECK(Ime::ImeClose() == 0);
  return 0;
}
