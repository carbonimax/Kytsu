#include "common/lruCache.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

void Check(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "LruCacheTests: failed: %s\n", message);
    std::abort();
  }
}

// Collect the objects reachable through ForEachItemBelow(), in visit order.
std::vector<std::string> Collect(Common::LeastRecentlyUsedCache<std::string, uint64_t> &cache,
                                 uint64_t tick) {
  std::vector<std::string> visited;
  cache.ForEachItemBelow(tick, [&](const std::string &object) { visited.push_back(object); });
  return visited;
}

void TestInsertAndVisitOrder() {
  Common::LeastRecentlyUsedCache<std::string, uint64_t> cache;
  const auto a = cache.Insert("a", 10);
  const auto b = cache.Insert("b", 20);
  const auto c = cache.Insert("c", 30);

  Check(a != b && b != c && a != c, "Insert returned duplicate ids");

  const auto all = Collect(cache, UINT64_MAX);
  Check(all.size() == 3 && all[0] == "a" && all[1] == "b" && all[2] == "c",
        "inserted items are not visited in insertion order");

  const auto below = Collect(cache, 20);
  Check(below.size() == 2 && below[0] == "a" && below[1] == "b",
        "ForEachItemBelow visited an item above the tick");

  const auto none = Collect(cache, 5);
  Check(none.empty(), "ForEachItemBelow visited items below an empty tick");
}

void TestEarlyExitCallback() {
  Common::LeastRecentlyUsedCache<std::string, uint64_t> cache;
  (void)cache.Insert("a", 10);
  (void)cache.Insert("b", 20);
  (void)cache.Insert("c", 30);

  std::vector<std::string> visited;
  cache.ForEachItemBelow(UINT64_MAX, [&](const std::string &object) {
    visited.push_back(object);
    return true; // stop after the first item
  });
  Check(visited.size() == 1 && visited[0] == "a", "boolean callback did not stop the walk");

  std::vector<std::string> all_visited;
  cache.ForEachItemBelow(UINT64_MAX, [&](const std::string &object) {
    all_visited.push_back(object);
    return false;
  });
  Check(all_visited.size() == 3, "false-returning callback did not visit every item");
}

void TestTouchReordersAndSkips() {
  Common::LeastRecentlyUsedCache<std::string, uint64_t> cache;
  const auto a = cache.Insert("a", 10);
  const auto b = cache.Insert("b", 20);
  const auto c = cache.Insert("c", 30);

  // Touching the last item must not change the order.
  cache.Touch(c, 35);
  auto order = Collect(cache, UINT64_MAX);
  Check(order.size() == 3 && order[0] == "a" && order[1] == "b" && order[2] == "c",
        "touching the newest item changed the order");

  // An older or equal tick must be ignored.
  cache.Touch(a, 10);
  cache.Touch(a, 5);
  order = Collect(cache, UINT64_MAX);
  Check(order[0] == "a" && order[1] == "b" && order[2] == "c",
        "an ignored touch changed the order");

  // Touching the oldest item moves it to the newest end.
  cache.Touch(a, 40);
  order = Collect(cache, UINT64_MAX);
  Check(order.size() == 3 && order[0] == "b" && order[1] == "c" && order[2] == "a",
        "touching an item did not move it to the newest end");

  // The touched item now carries its new tick for tick filtering
  // (a=40, b=20, c=35 after the touches above). A cutoff of 30 detects
  // a stale c tick: c is visited only if Touch(c, 35) updated it.
  const auto below = Collect(cache, 30);
  Check(below.size() == 1 && below[0] == "b",
        "touched item did not adopt its new tick");

  // Touch the middle item.
  cache.Touch(b, 45);
  order = Collect(cache, UINT64_MAX);
  Check(order.size() == 3 && order[0] == "c" && order[1] == "a" && order[2] == "b",
        "touching a middle item did not move it to the end");
}

void TestFreeAndIdReuse() {
  Common::LeastRecentlyUsedCache<std::string, uint64_t> cache;
  const auto a = cache.Insert("a", 10);
  const auto b = cache.Insert("b", 20);
  const auto c = cache.Insert("c", 30);

  // Free the first and the last items.
  cache.Free(a);
  cache.Free(c);
  auto order = Collect(cache, UINT64_MAX);
  Check(order.size() == 1 && order[0] == "b", "Free left a freed item in the walk");

  // Freed ids must be reused by later inserts.
  const auto d = cache.Insert("d", 40);
  Check(d == a || d == c, "Insert did not reuse a freed id");
  const auto e = cache.Insert("e", 50);
  Check(e != d && (e == a || e == c), "Insert reused the same freed id twice");

  order = Collect(cache, UINT64_MAX);
  Check(order.size() == 3 && order[0] == "b" && order[1] == "d" && order[2] == "e",
        "reused ids are not visited in tick order");

  // Touching a reused id must not disturb the other items.
  cache.Touch(d, 60);
  order = Collect(cache, UINT64_MAX);
  Check(order.size() == 3 && order[0] == "b" && order[1] == "e" && order[2] == "d",
        "touching a reused id changed the wrong items");

  // Free everything, then rebuild.
  cache.Free(b);
  cache.Free(d);
  cache.Free(e);
  Check(Collect(cache, UINT64_MAX).empty(), "freeing every item left items in the walk");

  const auto again = cache.Insert("again", 70);
  const auto order2 = Collect(cache, UINT64_MAX);
  Check(order2.size() == 1 && order2[0] == "again", "insert after a full free failed");
  cache.Touch(again, 70);
  Check(Collect(cache, 70).size() == 1, "touching a rebuilt item failed");
}

// TouchOnce with a per-object stamp must give exactly the order plain Touch calls give, through random touches,
// repeats within a tick, frees and re-inserts (a stamp left over from a freed object must not hide a touch).
void TestTouchOnceMatchesTouch() {
  using Cache = Common::LeastRecentlyUsedCache<uint32_t, uint64_t>;
  struct Obj {
    size_t id = 0;
    uint64_t stamp = UINT64_MAX;
    bool live = false;
  };
  Cache plain;
  Cache once;
  std::vector<Obj> plain_objs(64);
  std::vector<Obj> once_objs(64);
  uint64_t tick = 0;
  uint64_t rng = 12345;
  const auto next = [&] {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>(rng >> 33);
  };
  uint64_t repeats = 0;
  for (int step = 0; step < 200000; ++step) {
    const uint32_t op = next() % 100;
    const uint32_t index = next() % 64;
    if (op < 3) {
      ++tick;
    } else if (!plain_objs[index].live) {
      plain_objs[index] = {plain.Insert(index, tick), UINT64_MAX, true};
      // an Image keeps its stamp across Unregister/Register
      once_objs[index] = {once.Insert(index, tick), once_objs[index].stamp, true};
    } else if (op < 8) {
      plain.Free(plain_objs[index].id);
      once.Free(once_objs[index].id);
      plain_objs[index].live = false;
      once_objs[index].live = false;
    } else {
      plain.Touch(plain_objs[index].id, tick);
      if (once_objs[index].stamp == tick) {
        ++repeats;
      }
      once.TouchOnce(once_objs[index].id, tick, once_objs[index].stamp);
    }
    if (step % 1000 == 0) {
      std::vector<uint32_t> a;
      std::vector<uint32_t> b;
      plain.ForEachItemBelow(UINT64_MAX, [&](uint32_t o) { a.push_back(o); });
      once.ForEachItemBelow(UINT64_MAX, [&](uint32_t o) { b.push_back(o); });
      Check(a == b, "TouchOnce gave a different order than Touch");
    }
  }
  Check(repeats > 1000, "the random run did not exercise same-tick repeats");
}

} // namespace

int main() {
  TestInsertAndVisitOrder();
  TestEarlyExitCallback();
  TestTouchReordersAndSkips();
  TestFreeAndIdReuse();
  TestTouchOnceMatchesTouch();
  std::puts("LruCacheTests: all cases passed");
  return 0;
}
