#pragma once
#include "monitor.pb.h"
#include <string>
#include <string_view>

namespace lite {
// Binary status details distinguish an uncertain INSERT from unrelated UNKNOWN errors.
inline constexpr char commit_unknown[] = "lite.v1.commit_unknown";
[[nodiscard]] bool valid_host(std::string_view host);
[[nodiscard]] bool valid_sample(const v1::MonitorInfo& sample);
[[nodiscard]] bool valid_ack(const v1::MonitorInfo& sample, const v1::PushReply& ack);
[[nodiscard]] std::string new_sample_id();
[[nodiscard]] std::string sample_json(const v1::MonitorInfo& sample);
} // namespace lite
