// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "common/trophies.h"
#include <map>
#include <optional>
#include <string>

namespace Libs::LibNpUniversalDataSystem {
struct NpUniversalDataSystemEventPropertyArray {};

struct NpUniversalDataSystemEventPropertyObject {
	std::map<std::string, Common::Trophies::UdsInteger> integers;

	void SetInteger(const char* key, std::optional<Common::Trophies::UdsInteger> value) {
		if (value) {
			integers.insert_or_assign(key, *value);
		} else {
			integers.erase(key);
		}
	}
};

struct NpUniversalDataSystemEvent {
	std::string                              name;
	NpUniversalDataSystemEventPropertyObject properties;
};

}
