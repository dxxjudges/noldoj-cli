#pragma once

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "json.hpp"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace noldoj::cli {

inline bool isStdoutTty() {
#ifdef _WIN32
    return _isatty(_fileno(stdout)) != 0;
#else
    return isatty(fileno(stdout)) != 0;
#endif
}

namespace human_detail {

using nlohmann::json;

inline uint32_t nextCodePoint(const std::string& s, std::size_t& i) {
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (c0 < 0x80) { ++i; return c0; }
    if ((c0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
        uint32_t cp = ((c0 & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
        i += 2;
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
        uint32_t cp = ((c0 & 0x0F) << 12) |
                      ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(s[i + 2]) & 0x3F);
        i += 3;
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
        uint32_t cp = ((c0 & 0x07) << 18) |
                      ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                      ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(s[i + 3]) & 0x3F);
        i += 4;
        return cp;
    }
    ++i;
    return c0;
}

inline int charDisplayWidth(uint32_t cp) {
    if (cp < 0x20 || cp == 0x7F) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x20000 && cp <= 0x2FFFD) ||
        (cp >= 0x30000 && cp <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

inline std::size_t displayWidth(const std::string& s) {
    std::size_t w = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        w += static_cast<std::size_t>(charDisplayWidth(nextCodePoint(s, i)));
    }
    return w;
}

inline std::string padRight(const std::string& s, std::size_t targetWidth) {
    const std::size_t w = displayWidth(s);
    if (w >= targetWidth) return s;
    return s + std::string(targetWidth - w, ' ');
}

inline std::string truncateDisplay(const std::string& s, std::size_t maxWidth) {
    std::string cleaned;
    cleaned.reserve(s.size());
    for (char c : s) {
        if (c == '\r') continue;
        if (c == '\n' || c == '\t') cleaned.push_back(' ');
        else cleaned.push_back(c);
    }
    std::size_t w = 0;
    std::size_t i = 0;
    std::string out;
    while (i < cleaned.size()) {
        const std::size_t start = i;
        const int cw = charDisplayWidth(nextCodePoint(cleaned, i));
        if (w + static_cast<std::size_t>(cw) > maxWidth) {
            if (maxWidth >= 3) {
                // Trim tail to leave room for "..."
                while (!out.empty() && displayWidth(out) + 3 > maxWidth) {
                    out.pop_back();
                    while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) {
                        out.pop_back();
                    }
                }
                return out + "...";
            }
            break;
        }
        out.append(cleaned, start, i - start);
        w += static_cast<std::size_t>(cw);
    }
    return out;
}

inline std::string fieldLabel(const std::string& key) {
    static const std::unordered_map<std::string, std::string> kLabels = {
        {"id", "ID"},
        {"submission_id", "提交ID"},
        {"problem_id", "题号"},
        {"contest_id", "比赛ID"},
        {"exam_id", "试卷ID"},
        {"homework_id", "作业ID"},
        {"user_id", "用户ID"},
        {"entity_type", "类型"},
        {"entity_id", "ID"},
        {"feature_key", "功能"},
        {"title", "标题"},
        {"name", "名称"},
        {"label", "功能"},
        {"username", "用户名"},
        {"nickname", "昵称"},
        {"role", "角色"},
        {"email", "邮箱"},
        {"email_verified", "邮箱已验证"},
        {"status", "状态"},
        {"score", "得分"},
        {"total_score", "总分"},
        {"max_score", "满分"},
        {"pass_score", "及格分"},
        {"rank", "排名"},
        {"rating", "Rating"},
        {"difficulty", "难度"},
        {"language", "语言"},
        {"time_limit", "时限"},
        {"memory_limit", "内存限制"},
        {"time_used", "耗时"},
        {"memory_used", "内存"},
        {"total_time", "总耗时"},
        {"accepted_count", "通过"},
        {"submission_count", "提交"},
        {"participant_count", "参赛人数"},
        {"question_count", "题数"},
        {"total", "总数"},
        {"page", "页码"},
        {"limit", "每页"},
        {"size", "每页"},
        {"created_at", "创建时间"},
        {"updated_at", "更新时间"},
        {"start_time", "开始时间"},
        {"end_time", "结束时间"},
        {"ended_at", "结束时间"},
        {"submitted_at", "提交时间"},
        {"last_seen_at", "最近心跳"},
        {"is_public", "公开"},
        {"is_hidden", "隐藏"},
        {"enabled", "启用"},
        {"online", "在线"},
        {"banned", "封禁"},
        {"frozen", "封榜"},
        {"version", "版本"},
        {"platform", "平台"},
        {"hostname", "主机"},
        {"worker_id", "评测机ID"},
        {"active_jobs", "运行中任务"},
        {"max_threads", "并发线程"},
        {"active_claims", "活跃租约"},
        {"remote_enabled", "远端评测"},
        {"modId", "Mod ID"},
        {"mod_id", "Mod ID"},
        {"description", "说明"},
        {"message", "提示"},
        {"hint", "思路提示"},
        {"summary", "总结报告"},
        {"mode", "模式"},
        {"model", "模型"},
        {"url", "端点"},
        {"has_api_key", "已配密钥"},
        {"max_context_tokens", "上下文预算"},
        {"compile_output", "编译输出"},
        {"source_code", "源代码"},
        {"scopes", "权限范围"},
        {"expires_at", "过期时间"},
        {"type", "类型"},
        {"visibility", "可见性"},
        {"problem_type", "题型"},
        {"compare_mode", "比对模式"},
        {"ok", "成功"},
        {"count", "数量"},
        {"ts", "时间戳"},
        {"problems", "题目"},
        {"submissions", "提交"},
        {"contests", "比赛"},
        {"exams", "试卷"},
        {"homeworks", "作业"},
        {"users", "用户"},
        {"groups", "用户组"},
        {"articles", "文章"},
        {"announcements", "公告"},
        {"discussions", "讨论"},
        {"problem_sets", "题单"},
        {"leaderboard", "排行榜"},
        {"workers", "在线评测机"},
        {"mods", "模组"},
        {"mixins", "Mixin"},
        {"roles", "角色"},
        {"features", "AI 功能"},
        {"tags", "标签"},
        {"categories", "分类"},
        {"notifications", "通知"},
        {"messages", "私信"},
        {"test_cases", "测试点"},
        {"details", "测试点明细"},
        {"items", "列表"},
        {"catalog", "商店目录"},
        {"sources", "商店源"}
    };
    const auto it = kLabels.find(key);
    return it != kLabels.end() ? it->second : key;
}

inline std::string formatStatus(const std::string& raw) {
    if (raw == "accepted") return "✓ 通过 (AC)";
    if (raw == "wrong_answer") return "✗ 答案错误 (WA)";
    if (raw == "time_limit_exceeded") return "⏱ 超时 (TLE)";
    if (raw == "memory_limit_exceeded") return "⚠ 超内存 (MLE)";
    if (raw == "runtime_error") return "✗ 运行错误 (RE)";
    if (raw == "compile_error") return "✗ 编译错误 (CE)";
    if (raw == "system_error") return "⚠ 系统错误 (SE)";
    if (raw == "pending" || raw == "pending_rejudge" || raw == "pending_review") return "… 等待中";
    if (raw == "running" || raw == "compiling" || raw == "judging") return "… 评测中";
    if (raw == "skipped") return "- 已跳过";
    if (raw == "graded") return "已批改";
    if (raw == "grading") return "批改中";
    if (raw == "submitted") return "已提交";
    return raw;
}

inline std::string formatDifficulty(long long d) {
    switch (d) {
        case 1: return "入门";
        case 2: return "普及-";
        case 3: return "普及/提高-";
        case 4: return "普及+/提高";
        case 5: return "提高+/省选-";
        case 6: return "省选/NOI";
        default: return d == 0 ? "未定级" : std::to_string(d);
    }
}

inline std::string formatScalar(const std::string& key, const json& v) {
    if (v.is_null()) return "-";
    if (v.is_boolean()) return v.get<bool>() ? "是" : "否";
    if (v.is_number_integer() || v.is_number_unsigned()) {
        const long long n = v.get<long long>();
        if (key == "difficulty") return formatDifficulty(n);
        if (key == "time_used" || key == "time_limit" || key == "total_time") return std::to_string(n) + "ms";
        if (key == "memory_used") return std::to_string(n) + "KB";
        if (key == "memory_limit") return std::to_string(n) + "MB";
        return std::to_string(n);
    }
    if (v.is_number_float()) {
        std::ostringstream os;
        os << v.get<double>();
        return os.str();
    }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (key == "status") return formatStatus(s);
        return s.empty() ? "-" : s;
    }
    if (v.is_array()) {
        if (v.empty()) return "（空）";
        bool allScalar = true;
        for (const auto& item : v) {
            if (item.is_object() || item.is_array()) { allScalar = false; break; }
        }
        if (allScalar) {
            std::string joined;
            for (std::size_t i = 0; i < v.size(); ++i) {
                if (i > 0) joined += ", ";
                joined += formatScalar("", v[i]);
            }
            return joined;
        }
        return std::to_string(v.size()) + " 项";
    }
    if (v.is_object()) {
        // AI 设置视图中常见的 effective 对象简短摘要
        if (v.contains("enabled") && v.contains("model")) {
            std::string en = v["enabled"].is_null() ? "跟随全局" : (v["enabled"].get<bool>() ? "启用" : "禁用");
            std::string md = v.value("model", std::string());
            return en + (md.empty() ? "" : (" / " + md));
        }
        return "（" + std::to_string(v.size()) + " 个字段）";
    }
    return v.dump();
}

inline std::vector<std::string> pickTableColumns(const json& rows) {
    static const std::vector<std::string> kPreferred = {
        "rank", "id", "submission_id", "problem_id", "worker_id", "feature_key",
        "title", "name", "label", "username", "nickname", "role", "status",
        "difficulty", "language", "score", "total_score", "rating",
        "accepted_count", "submission_count", "online", "enabled", "effective",
        "time_used", "memory_used", "active_jobs", "max_threads", "platform",
        "start_time", "end_time", "created_at", "last_seen_at"
    };
    std::vector<std::string> cols;
    const json& first = rows.front();
    if (!first.is_object()) return cols;

    for (const auto& k : kPreferred) {
        if (first.contains(k)) cols.push_back(k);
        if (cols.size() >= 7) return cols;
    }
    for (auto it = first.begin(); it != first.end(); ++it) {
        if (cols.size() >= 7) break;
        if (it.value().is_object() || it.value().is_array()) continue;
        if (std::find(cols.begin(), cols.end(), it.key()) == cols.end()) {
            cols.push_back(it.key());
        }
    }
    return cols;
}

inline std::string renderTable(const json& rows) {
    if (!rows.is_array() || rows.empty()) return "（暂无数据）\n";
    if (!rows.front().is_object()) {
        std::ostringstream out;
        for (const auto& item : rows) out << "  - " << formatScalar("", item) << "\n";
        return out.str();
    }

    const auto cols = pickTableColumns(rows);
    if (cols.empty()) return "（暂无可展示字段）\n";

    std::vector<std::size_t> widths(cols.size(), 0);
    for (std::size_t c = 0; c < cols.size(); ++c) {
        widths[c] = std::min<std::size_t>(28, std::max<std::size_t>(4, displayWidth(fieldLabel(cols[c]))));
    }

    std::vector<std::vector<std::string>> cells;
    cells.reserve(rows.size());
    for (const auto& row : rows) {
        std::vector<std::string> r;
        r.reserve(cols.size());
        for (std::size_t c = 0; c < cols.size(); ++c) {
            const std::string text = row.contains(cols[c])
                ? truncateDisplay(formatScalar(cols[c], row[cols[c]]), 30)
                : "-";
            widths[c] = std::max(widths[c], std::min<std::size_t>(30, displayWidth(text)));
            r.push_back(text);
        }
        cells.push_back(std::move(r));
    }

    std::ostringstream out;
    for (std::size_t c = 0; c < cols.size(); ++c) {
        if (c > 0) out << "  ";
        out << padRight(fieldLabel(cols[c]), widths[c]);
    }
    out << "\n";
    for (std::size_t c = 0; c < cols.size(); ++c) {
        if (c > 0) out << "  ";
        out << std::string(widths[c], '-');
    }
    out << "\n";
    for (const auto& r : cells) {
        for (std::size_t c = 0; c < cols.size(); ++c) {
            if (c > 0) out << "  ";
            out << padRight(r[c], widths[c]);
        }
        out << "\n";
    }
    return out.str();
}

inline void renderObject(std::ostringstream& out, const json& obj, int indent = 0) {
    const std::string pad(static_cast<std::size_t>(indent) * 2, ' ');

    // 针对 AI 总结与 AI 提示：优先直接打印正文，阅读体验最好
    if (indent == 0 && obj.contains("summary") && obj["summary"].is_string()) {
        if (obj.contains("title") && obj["title"].is_string()) {
            out << "标题: " << obj["title"].get<std::string>() << "\n";
        }
        if (obj.contains("mode") && obj["mode"].is_string()) {
            out << "模式: " << obj["mode"].get<std::string>() << "\n";
        }
        if (obj.contains("compactionStats") && obj["compactionStats"].is_object()) {
            const auto& cs = obj["compactionStats"];
            out << "上下文压缩: " << cs.value("rounds", 0) << " 轮（节省约 "
                << cs.value("savedTokens", 0) << " tokens）\n";
        }
        if (obj.contains("toolsUsed") && obj["toolsUsed"].is_array()) {
            out << "调用工具次数: " << obj["toolsUsed"].size() << "\n";
        }
        out << "\n" << obj["summary"].get<std::string>() << "\n";
        return;
    }
    if (indent == 0 && obj.contains("hint") && obj["hint"].is_string() && obj.size() <= 3) {
        out << "AI 思路提示:\n\n" << obj["hint"].get<std::string>() << "\n";
        return;
    }

    // 优先输出标量字段，再输出列表/子对象
    std::vector<std::string> scalarKeys;
    std::vector<std::string> arrayKeys;
    std::vector<std::string> objectKeys;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (it.value().is_array()) arrayKeys.push_back(it.key());
        else if (it.value().is_object()) objectKeys.push_back(it.key());
        else scalarKeys.push_back(it.key());
    }

    for (const auto& k : scalarKeys) {
        const auto& v = obj[k];
        if (v.is_string() && v.get<std::string>().find('\n') != std::string::npos) {
            out << pad << fieldLabel(k) << ":\n";
            std::istringstream iss(v.get<std::string>());
            std::string line;
            int shown = 0;
            while (std::getline(iss, line) && shown < 20) {
                out << pad << "  " << line << "\n";
                ++shown;
            }
            if (shown >= 20 && iss.good()) out << pad << "  ...（更多内容请加 --json 查看）\n";
        } else {
            out << pad << fieldLabel(k) << ": " << formatScalar(k, v) << "\n";
        }
    }

    for (const auto& k : objectKeys) {
        const auto& v = obj[k];
        if (v.empty()) {
            out << pad << fieldLabel(k) << ": （空）\n";
            continue;
        }
        if (indent >= 2) {
            out << pad << fieldLabel(k) << ": " << v.dump() << "\n";
        } else {
            out << "\n" << pad << "【" << fieldLabel(k) << "】\n";
            renderObject(out, v, indent + 1);
        }
    }

    for (const auto& k : arrayKeys) {
        const auto& arr = obj[k];
        out << "\n" << pad << "【" << fieldLabel(k) << "（" << arr.size() << " 条）】\n";
        out << renderTable(arr);
    }
}

}  // namespace human_detail

inline std::string formatHuman(const nlohmann::json& data) {
    std::ostringstream out;
    if (data.is_array()) {
        out << human_detail::renderTable(data);
        out << "共 " << data.size() << " 条。\n";
        return out.str();
    }
    if (data.is_object()) {
        human_detail::renderObject(out, data, 0);
        return out.str();
    }
    out << human_detail::formatScalar("", data) << "\n";
    return out.str();
}

}  // namespace noldoj::cli
