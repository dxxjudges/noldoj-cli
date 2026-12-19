#include "cli/runner.hpp"

#include <chrono>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "cli/handlers.hpp"
#include "cli/human_format.hpp"
#include "core/keyring.hpp"
#include "core/url.hpp"
#include "json.hpp"

using nlohmann::json;
namespace fs = std::filesystem;

namespace noldoj::cli {
namespace {

const char* kMaskedHint = "（已隐藏）";

// ---------- 通用小工具 ----------

std::string readTextFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("无法读取文件: " + path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string readStdin() {
    return std::string(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
}

// --input 的统一取值规则："-" 读标准输入；存在的文件读文件；其余按 JSON 文本处理。
std::string readInputPayload(const std::string& input) {
    if (input == "-") return readStdin();
    std::error_code ec;
    if (fs::is_regular_file(input, ec)) return readTextFile(input);
    return input;
}

void writeBinaryFile(const std::string& path, const std::string& content) {
    const fs::path target(path);
    if (target.has_parent_path()) fs::create_directories(target.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("无法写入文件: " + path);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string trim(const std::string& value) {
    const std::size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    const std::size_t end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

std::string promptLine(const std::string& prompt) {
    std::cerr << prompt;
    std::string line;
    if (!std::getline(std::cin, line)) throw std::runtime_error("输入已中断");
    return trim(line);
}

std::string masked(const std::string& token) {
    if (token.empty()) return kMaskedHint;
    if (token.size() <= 16) return std::string(4, '*');
    return token.substr(0, 8) + "..." + token.substr(token.size() - 6);
}

std::vector<std::string> splitComma(const std::string& value) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t comma = value.find(',', start);
        const std::size_t end = comma == std::string::npos ? value.size() : comma;
        std::string part = trim(value.substr(start, end - start));
        if (!part.empty()) out.push_back(part);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

std::string replaceAll(std::string text, const std::string& from, const std::string& to) {
    if (from.empty()) return text;
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::string jsonKey(const std::string& flagName) {
    std::string key = flagName;
    for (char& c : key) {
        if (c == '-') c = '_';
    }
    return key;
}

// 字段发送到服务端时使用的键：优先使用 FlagSpec::jsonName（适配 modId 这类驼峰字段）。
std::string jsonKey(const FlagSpec& flag) {
    return flag.jsonName.empty() ? jsonKey(flag.name) : flag.jsonName;
}

bool parseBool(const std::string& raw) {
    const std::string value = trim(raw);
    if (value.empty() || value == "true" || value == "1" || value == "yes" || value == "on") return true;
    if (value == "false" || value == "0" || value == "no" || value == "off") return false;
    throw std::runtime_error("无法解析布尔值: " + raw);
}

json flagToJson(const FlagSpec& flag, const std::string& raw) {
    switch (flag.type) {
        case FlagType::String: {
            if (!raw.empty() && raw.front() == '@') return readTextFile(raw.substr(1));
            return raw;
        }
        case FlagType::Int: {
            if (trim(raw) == "null") return nullptr;
            if (raw.empty()) throw std::runtime_error("选项 --" + flag.name + " 需要整数值");
            return std::stoll(raw);
        }
        case FlagType::Float: {
            if (raw.empty()) throw std::runtime_error("选项 --" + flag.name + " 需要数字值");
            return std::stod(raw);
        }
        case FlagType::Bool:
            return parseBool(raw);
        case FlagType::Json: {
            const std::string text = (!raw.empty() && raw.front() == '@') ? readTextFile(raw.substr(1)) : raw;
            try {
                return json::parse(text);
            } catch (const std::exception& e) {
                throw std::runtime_error("选项 --" + flag.name + " 不是合法 JSON: " + e.what());
            }
        }
        case FlagType::IntList: {
            json array = json::array();
            for (const auto& part : splitComma(raw)) array.push_back(std::stoll(part));
            return array;
        }
        case FlagType::StrList: {
            json array = json::array();
            for (const auto& part : splitComma(raw)) array.push_back(part);
            return array;
        }
    }
    return raw;
}

std::string scalarToString(const FlagSpec& flag, const std::string& raw) {
    if (flag.type == FlagType::Bool) return parseBool(raw) ? "true" : "false";
    return raw;
}

bool isTerminalSubmissionStatus(const std::string& status) {
    static const std::set<std::string> kFinal = {
        "accepted", "wrong_answer", "time_limit_exceeded", "memory_limit_exceeded",
        "runtime_error", "compile_error", "system_error"};
    return kFinal.count(status) > 0;
}

bool isTerminalRunStatus(const std::string& status) {
    static const std::set<std::string> kNonFinal = {"pending", "queued", "running", "compiling", ""};
    return kNonFinal.count(status) == 0;
}

// 后端仅允许登录会话（JWT）调用、明确拒绝私人令牌的接口。
// CLI 只持有私人令牌，调用必然 403，因此在本地直接给出明确提示。
bool isSessionOnlyCommand(const std::string& group, const std::string& name) {
    static const std::set<std::string> kSessionOnly = {
        "auth/change-password", "user/sudo-login", "user/reset-password"};
    return kSessionOnly.count(group + "/" + name) > 0;
}

// ---------- 参数解析 ----------

struct Invocation {
    GlobalOptions opts;
    std::vector<std::string> words;
    std::vector<std::pair<std::string, std::string>> commandFlags;
    bool help = false;
    bool version = false;
};

Invocation parseInvocation(int argc, char** argv) {
    Invocation inv;

    auto takeValue = [&](int& index, const std::string& flagName) -> std::string {
        if (index + 1 >= argc) throw std::runtime_error("选项 --" + flagName + " 缺少值");
        return argv[++index];
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--") {
            for (++i; i < argc; ++i) inv.words.push_back(argv[i]);
            break;
        }
        if (arg == "--help" || arg == "-h") {
            inv.help = true;
            continue;
        }
        if (arg == "--version" || arg == "-v") {
            inv.version = true;
            continue;
        }
        if (arg == "-o") {
            inv.opts.output = takeValue(i, "output");
            continue;
        }
        if (arg == "-X") {
            inv.commandFlags.emplace_back("method", takeValue(i, "method"));
            continue;
        }
        if (arg == "-f") {
            // -f 为类型化字段（与 gh api 对齐）
            inv.commandFlags.emplace_back("field", takeValue(i, "field"));
            continue;
        }
        if (arg == "-F") {
            // -F 为字符串字段（与 gh api 对齐）
            inv.commandFlags.emplace_back("raw-field", takeValue(i, "raw-field"));
            continue;
        }
        if (arg == "-H") {
            inv.commandFlags.emplace_back("header", takeValue(i, "header"));
            continue;
        }
        if (arg == "-i") {
            inv.opts.includeHeaders = true;
            continue;
        }
        if (arg.rfind("--", 0) == 0) {
            const std::size_t eq = arg.find('=');
            std::string name = eq == std::string::npos ? arg.substr(2) : arg.substr(2, eq - 2);
            std::optional<std::string> inlineValue =
                eq == std::string::npos ? std::nullopt : std::optional<std::string>(arg.substr(eq + 1));

            const auto valueFor = [&](const std::string& flagName) {
                if (inlineValue) return *inlineValue;
                return takeValue(i, flagName);
            };

            if (name == "site") inv.opts.site = valueFor(name);
            else if (name == "access-token") inv.opts.token = valueFor(name);
            else if (name == "config-dir") inv.opts.configDir = valueFor(name);
            else if (name == "body-json") inv.opts.bodyJson = valueFor(name);
            else if (name == "body-json-file") inv.opts.bodyJsonFile = valueFor(name);
            else if (name == "output") inv.opts.output = valueFor(name);
            else if (name == "raw") inv.opts.raw = true;
            else if (name == "json") inv.opts.jsonOutput = true;
            else if (name == "human" || name == "pretty") inv.opts.human = true;
            else if (name == "verbose") inv.opts.verbose = true;
            else if (name == "include") inv.opts.includeHeaders = true;
            else if (name == "paginate") inv.opts.paginate = true;
            else if (name == "yes" || name == "y") inv.opts.yes = true;
            else if (name == "jq") inv.opts.jq = valueFor(name);
            else if (name == "input") {
                // --input 的值可能是 "-"（标准输入），必须强制消费下一个参数
                inv.opts.input = inlineValue ? *inlineValue : takeValue(i, "input");
                inv.opts.inputSet = true;
            }
            else {
                std::string value;
                if (inlineValue) {
                    value = *inlineValue;
                } else if (i + 1 < argc && std::string(argv[i + 1]).rfind("-", 0) != 0) {
                    value = argv[++i];
                }
                inv.commandFlags.emplace_back(name, value);
            }
            continue;
        }
        inv.words.push_back(arg);
    }
    return inv;
}

Args parseCommandFlags(const CommandSpec& spec, const Invocation& inv, bool bodyProvided) {
    Args args;
    args.positional = inv.words.size() > 2 ? std::vector<std::string>(inv.words.begin() + 2, inv.words.end())
                                          : std::vector<std::string>();

    std::set<std::string> known;
    for (const auto& flag : spec.flags) known.insert(flag.name);

    for (const auto& [name, value] : inv.commandFlags) {
        if (known.count(name) == 0) {
            std::string available;
            for (const auto& flag : spec.flags) {
                if (!available.empty()) available += ", ";
                available += "--" + flag.name;
            }
            throw std::runtime_error("未知选项 --" + name + "；该命令可用选项: " + (available.empty() ? "（无）" : available));
        }
        args.entries.emplace_back(name, value);
        args.values[name] = value;
        args.present.insert(name);
    }

    for (const auto& flag : spec.flags) {
        if (!flag.required || args.has(flag.name)) continue;
        // 通过 --input 等方式直接提供请求体时，允许省略必填的请求体选项
        if (bodyProvided && flag.place == FlagPlace::Body) continue;
        throw std::runtime_error("缺少必填选项 --" + flag.name);
    }
    return args;
}

// ---------- 运行时构建 ----------

Runtime buildRuntime(const GlobalOptions& opts, bool needSite) {
    Runtime rt;
    rt.opts = opts;

    const std::string dir = opts.configDir.empty() ? defaultConfigDir() : opts.configDir;
    rt.configPath = dir + "/config.json";
    rt.credentialsPath = dir + "/credentials.json";

    std::string created;
    rt.config = loadConfig(rt.configPath, true, &created);
    if (!created.empty()) {
        std::cerr << "已创建默认配置文件: " << created << "\n";
        // 首次启动即生成 256 位随机主密钥，写入系统凭据库（不可用时回退到本机文件）。
        std::cerr << "已生成凭据加密主密钥（" << loadOrCreateMasterKey(dir).source << "）\n";
    }
    rt.credentials = loadCredentials(rt.credentialsPath);

    if (!needSite) return rt;

    rt.site = resolveSite(rt.config, opts.site);
    rt.credential = &rt.credentials.sites[rt.site.base_url];

    if (!opts.token.empty()) {
        // 与服务端一致：去掉首尾空白，避免 `Bearer <token>\n` 导致鉴权失败
        rt.tokens = makeStaticTokenProvider(trim(opts.token));
    } else {
        rt.tokens = makeStoredTokenProvider(*rt.credential, [&rt]() { rt.persistCredentials(); });
    }
    rt.transport = makeHttpTransport();
    rt.api = std::make_unique<ApiClient>(*rt.transport, rt.site, rt.tokens.get(), opts.verbose);
    return rt;
}

// ---------- 输出 ----------

int printError(const ApiResponse& response) {
    if (response.isJson && response.data.is_object()) {
        const int code = response.data.value("code", 0);
        const std::string reason = response.data.value("reason", std::string());
        const std::string message = response.data.value("message", std::string());
        std::cerr << "错误: HTTP " << response.status;
        if (!reason.empty()) std::cerr << " " << reason;
        if (code != 0) std::cerr << " (" << code << ")";
        if (!message.empty()) std::cerr << ": " << message;
        std::cerr << "\n";
        if (code >= 1 && code <= 6) return code;
        return 1;
    }

    std::cerr << "错误: HTTP " << response.status << "\n";
    if (!response.rawBody.empty()) {
        std::string body = response.rawBody;
        if (body.size() > 500) body = body.substr(0, 500) + "...";
        std::cerr << body << "\n";
    }
    return 1;
}

std::string downloadName(const CommandSpec& spec, const Args& args) {
    std::string pattern = spec.downloadName.empty() ? "response.bin" : spec.downloadName;
    for (const auto& flag : spec.flags) {
        const std::string placeholder = "{" + flag.name + "}";
        if (pattern.find(placeholder) == std::string::npos) continue;
        std::string value = args.get(flag.name);
        if (flag.name == "format" && value.empty()) value = "zip";
        if (flag.name == "filename") value = fs::path(value).filename().string();
        pattern = replaceAll(pattern, placeholder, value.empty() ? flag.name : value);
    }
    return pattern;
}

void printJsonOrHuman(const Runtime& rt, const json& data, bool allowAutoHuman = true) {
    const bool useHuman = rt.opts.human ||
        (allowAutoHuman && !rt.opts.jsonOutput && !rt.opts.raw && rt.opts.jq.empty() && isStdoutTty());
    if (useHuman) {
        std::cout << formatHuman(data);
    } else {
        std::cout << (rt.opts.raw ? data.dump() : data.dump(2)) << "\n";
    }
}

int render(Runtime& rt, const CommandSpec& spec, const Args& args, const ApiResponse& response) {
    if (response.status < 200 || response.status >= 300) return printError(response);

    const bool wantsFile = spec.download || !rt.opts.output.empty();
    if (wantsFile) {
        std::string path = rt.opts.output;
        if (path.empty()) path = downloadName(spec, args);
        if (path == "-") {
            std::cout << response.rawBody;
            return 0;
        }
        writeBinaryFile(path, response.rawBody);
        std::cerr << "已保存到 " << fs::absolute(path).string() << "（" << response.rawBody.size() << " 字节）\n";
        return 0;
    }

    if (response.isJson) {
        printJsonOrHuman(rt, response.data, spec.group != "api");
    } else if (!response.rawBody.empty()) {
        std::cout << response.rawBody << "\n";
    } else {
        std::cout << "（空响应）\n";
    }
    return 0;
}

// ---------- 通用请求执行 ----------

int runGeneric(Runtime& rt, const CommandSpec& spec, const Args& args) {
    std::string path = spec.path;

    for (const auto& flag : spec.flags) {
        if (flag.place != FlagPlace::Path) continue;
        if (!args.has(flag.name)) {
            if (flag.required) throw std::runtime_error("缺少路径参数 --" + flag.name);
            continue;
        }
        path = replaceAll(path, ":" + flag.name, percentEncode(args.get(flag.name)));
    }
    if (path.find(':') != std::string::npos) {
        throw std::runtime_error("命令路径缺少参数: " + path);
    }

    std::vector<std::pair<std::string, std::string>> query;
    for (const auto& flag : spec.flags) {
        if (flag.place != FlagPlace::Query || !args.has(flag.name)) continue;
        query.emplace_back(jsonKey(flag), scalarToString(flag, args.get(flag.name)));
    }

    json body = json::object();
    bool hasBody = false;
    if (rt.opts.inputSet) {
        // 统一入口：JSON 字符串 / 文件 / 标准输入
        json parsed;
        try {
            parsed = json::parse(readInputPayload(rt.opts.input));
        } catch (const std::exception& e) {
            throw std::runtime_error("--input 不是合法 JSON: " + std::string(e.what()));
        }
        if (!parsed.is_object()) throw std::runtime_error("--input 必须是 JSON 对象");
        body = parsed;
        hasBody = true;
    } else {
        if (!rt.opts.bodyJson.empty()) {
            try {
                body = json::parse(rt.opts.bodyJson);
            } catch (const std::exception& e) {
                throw std::runtime_error("--body-json 不是合法 JSON: " + std::string(e.what()));
            }
            if (!body.is_object()) throw std::runtime_error("--body-json 必须是 JSON 对象");
            hasBody = true;
        }
        if (!rt.opts.bodyJsonFile.empty()) {
            const std::string text = readTextFile(rt.opts.bodyJsonFile);
            json extra;
            try {
                extra = json::parse(text);
            } catch (const std::exception& e) {
                throw std::runtime_error("--body-json-file 不是合法 JSON: " + std::string(e.what()));
            }
            if (!extra.is_object()) throw std::runtime_error("--body-json-file 必须是 JSON 对象");
            if (!hasBody) body = json::object();
            for (auto it = extra.begin(); it != extra.end(); ++it) body[it.key()] = it.value();
            hasBody = true;
        }
    }
    for (const auto& flag : spec.flags) {
        if (flag.place != FlagPlace::Body || !args.has(flag.name)) continue;
        body[jsonKey(flag)] = flagToJson(flag, args.get(flag.name));
        hasBody = true;
    }
    if (!hasBody && (spec.method == "POST" || spec.method == "PUT" || spec.method == "PATCH")) {
        body = json::object();
        hasBody = true;
    }

    const bool attachAuth = spec.auth != AuthMode::None;
    const ApiResponse response = rt.requestJson(spec.method, path, query, hasBody ? &body : nullptr, attachAuth);
    return render(rt, spec, args, response);
}

// ---------- 上传相关 ----------

RequestBody buildMultipart(const std::vector<std::pair<std::string, std::string>>& fields,
                           const std::vector<std::pair<std::string, std::string>>& files,
                           std::string& contentType) {
    const std::string boundary = "----noldoj-cli-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    contentType = "multipart/form-data; boundary=" + boundary;

    RequestBody body;
    auto addText = [&body](const std::string& text) { body.segments.push_back(BodySegment{BodySegment::Kind::Memory, text, "", text.size()}); };

    for (const auto& [name, value] : fields) {
        std::string part = "--" + boundary + "\r\n";
        part += "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n";
        part += value + "\r\n";
        addText(part);
        body.segments.back().length = part.size();
        body.segments.back().data = part;
    }

    for (const auto& [field, filePath] : files) {
        if (!fs::exists(filePath)) throw std::runtime_error("文件不存在: " + filePath);
        const std::string filename = fs::path(filePath).filename().string();
        std::string header = "--" + boundary + "\r\n";
        header += "Content-Disposition: form-data; name=\"" + field + "\"; filename=\"" + filename + "\"\r\n";
        header += "Content-Type: application/octet-stream\r\n\r\n";

        BodySegment head;
        head.kind = BodySegment::Kind::Memory;
        head.data = header;
        head.length = header.size();
        body.segments.push_back(head);

        BodySegment filePart;
        filePart.kind = BodySegment::Kind::File;
        filePart.path = filePath;
        filePart.length = static_cast<std::size_t>(fs::file_size(filePath));
        body.segments.push_back(filePart);

        BodySegment tail;
        tail.kind = BodySegment::Kind::Memory;
        tail.data = "\r\n";
        tail.length = 2;
        body.segments.push_back(tail);
    }

    BodySegment end;
    end.kind = BodySegment::Kind::Memory;
    end.data = "--" + boundary + "--\r\n";
    end.length = end.data.size();
    body.segments.push_back(end);
    return body;
}

int sendMultipart(Runtime& rt, const CommandSpec& spec, const Args& args, const std::string& path,
                  const std::vector<std::pair<std::string, std::string>>& files) {
    std::string contentType;
    RequestBody body = buildMultipart({}, files, contentType);

    ApiCall call;
    call.method = spec.method;
    call.path = path;
    call.body = std::move(body);
    call.contentType = contentType;
    call.attachAuth = true;
    const ApiResponse response = rt.api->call(call);
    return render(rt, spec, args, response);
}

// ---------- 轮询 ----------

int pollSubmission(Runtime& rt, long long submissionId, bool briefOutput) {
    std::string lastStatus;
    ApiResponse response;
    for (int attempt = 0; attempt < 240; ++attempt) {
        response = rt.requestJson("GET", "/submissions/" + std::to_string(submissionId), {}, nullptr, true);
        if (response.status < 200 || response.status >= 300) return printError(response);

        const std::string status = response.data.value("status", std::string());
        if (status != lastStatus) {
            std::cerr << "提交 #" << submissionId << " 状态: " << (status.empty() ? "未知" : status) << "\n";
            lastStatus = status;
        }
        if (isTerminalSubmissionStatus(status)) {
            printJsonOrHuman(rt, response.data, true);
            return status == "accepted" ? 0 : 0;
        }
        if (!briefOutput) {
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }
    std::cerr << "轮询超时，请稍后用 `noldoj submission get --id " << submissionId << "` 查看结果。\n";
    return 1;
}

int pollIdeRun(Runtime& rt, long long runId) {
    std::string lastStatus;
    ApiResponse response;
    for (int attempt = 0; attempt < 240; ++attempt) {
        response = rt.requestJson("GET", "/ide/run/" + std::to_string(runId), {}, nullptr, true);
        if (response.status < 200 || response.status >= 300) return printError(response);

        const std::string status = response.data.value("status", std::string());
        if (status != lastStatus) {
            std::cerr << "运行 #" << runId << " 状态: " << (status.empty() ? "未知" : status) << "\n";
            lastStatus = status;
        }
        if (isTerminalRunStatus(status)) {
            printJsonOrHuman(rt, response.data, true);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    std::cerr << "轮询超时，请稍后用 `noldoj ide run-status --id " << runId << "` 查看结果。\n";
    return 1;
}

}  // namespace

// =================  handlers  =================

int cmdAuthStatus(Runtime& rt, const Args& args) {
    std::cout << "站点: " << rt.site.name << "\n";
    std::cout << "地址: " << rt.site.base_url << "\n";

    if (!rt.opts.token.empty()) {
        std::cout << "来源: --access-token（临时覆盖，不写入本地）\n";
        std::cout << "令牌: " << masked(rt.opts.token) << "\n";
        return 0;
    }

    const CredentialEntry& entry = *rt.credential;
    if (entry.personal_token.empty()) {
        std::cout << "状态: 未配置私人令牌（仅可访问公开接口）\n";
        std::cout << "提示: 用 `noldoj site add --name <名称> --url <地址> --token <pat>` 配置站点，"
                     "或用 `noldoj auth set-token --token <pat>` 更新当前站点令牌。\n";
        return 0;
    }
    std::cout << "来源: 站点凭证文件\n";
    std::cout << "令牌: " << masked(entry.personal_token) << "（私人令牌，长期有效，无需刷新）\n";
    return 0;
}

int cmdSetToken(Runtime& rt, const Args& args) {
    std::string token = trim(args.get("token"));
    if (!args.get("token-file").empty()) token = trim(readTextFile(args.get("token-file")));
    if (token.empty()) token = promptLine("私人令牌: ");
    if (token.empty()) throw std::runtime_error("私人令牌不能为空");

    rt.credential->personal_token = token;
    rt.persistCredentials();

    std::cout << "已为站点 `" << rt.site.name << "` 保存私人令牌: " << masked(token) << "\n";
    std::cout << "私人令牌视为长期有效的 access token，请求时不会触发刷新。\n";
    return 0;
}

int cmdSudoLogin(Runtime& rt, const Args& args) {
    json body = json::object();
    body["user_id"] = std::stoll(args.get("user-id"));

    ApiResponse response = rt.requestJson("POST", "/users/sudo-login", {}, &body, true);
    if (response.status < 200 || response.status >= 300) return printError(response);

    printJsonOrHuman(rt, response.data, true);
    if (response.data.contains("access_token")) {
        std::cout << "提示: 返回的 access_token 为临时令牌，可用 --access-token <token> 直接使用（不会写入本地）。\n";
    }
    return 0;
}

int cmdSubmit(Runtime& rt, const Args& args) {
    json body = json::object();
    body["problem_id"] = std::stoll(args.get("problem-id"));

    std::string language = args.get("language");
    if (language.empty()) language = rt.site.default_language;
    body["language"] = language;

    std::string source;
    const std::string sourceFile = args.get("source-file");
    if (!sourceFile.empty()) {
        source = sourceFile == "-" ? readStdin() : readTextFile(sourceFile);
    } else {
        source = args.get("source-code");
    }
    if (source.empty() && !args.has("answer-data") && !args.has("files")) {
        throw std::runtime_error("请通过 --source-code、--source-file、--files 或 --answer-data 指定代码或答案");
    }
    if (!source.empty()) body["source_code"] = source;
    if (args.has("answer-data")) body["answer_data"] = args.get("answer-data");
    if (args.has("files")) {
        const std::string rawFiles = args.get("files");
        const std::string text = (!rawFiles.empty() && rawFiles.front() == '@') ? readTextFile(rawFiles.substr(1)) : rawFiles;
        try {
            body["files"] = json::parse(text);
        } catch (const std::exception& e) {
            throw std::runtime_error("选项 --files 不是合法 JSON: " + std::string(e.what()));
        }
    }
    if (args.has("contest-id")) body["contest_id"] = std::stoll(args.get("contest-id"));
    if (args.has("virtual-contest-id")) body["virtual_contest_id"] = std::stoll(args.get("virtual-contest-id"));
    if (args.has("exam-id")) body["exam_id"] = std::stoll(args.get("exam-id"));
    if (args.has("homework-id")) body["homework_id"] = std::stoll(args.get("homework-id"));
    if (args.has("homework-question-id")) body["homework_question_id"] = std::stoll(args.get("homework-question-id"));

    ApiResponse response = rt.requestJson("POST", "/submissions", {}, &body, true);
    if (response.status < 200 || response.status >= 300) return printError(response);

    const long long submissionId = response.data.value("submission_id", 0LL);
    std::cout << "提交 #" << submissionId << " 已创建。\n";
    if (args.has("watch") && parseBool(args.get("watch")) && submissionId > 0) return pollSubmission(rt, submissionId, true);
    return 0;
}

int cmdWatchSubmission(Runtime& rt, const Args& args) {
    return pollSubmission(rt, std::stoll(args.get("id")), false);
}

int cmdIdeRun(Runtime& rt, const Args& args) {
    json body = json::object();
    body["language"] = args.get("language");

    std::string source;
    const std::string sourceFile = args.get("source-file");
    if (!sourceFile.empty()) {
        source = sourceFile == "-" ? readStdin() : readTextFile(sourceFile);
    } else {
        source = args.get("source-code");
    }
    if (source.empty()) throw std::runtime_error("请通过 --source-code 或 --source-file 指定代码");
    body["source_code"] = source;

    const std::string stdinFile = args.get("stdin-file");
    if (!stdinFile.empty()) body["stdin"] = stdinFile == "-" ? readStdin() : readTextFile(stdinFile);
    else if (args.has("stdin")) body["stdin"] = args.get("stdin");

    ApiResponse response = rt.requestJson("POST", "/ide/run", {}, &body, true);
    if (response.status < 200 || response.status >= 300) return printError(response);

    const long long runId = response.data.value("run_id", 0LL);
    std::cout << "运行 #" << runId << " 已排队。\n";
    if (args.has("wait") && parseBool(args.get("wait")) && runId > 0) return pollIdeRun(rt, runId);
    return 0;
}

int cmdImportProblem(Runtime& rt, const Args& args) {
    return sendMultipart(rt, *findCommand("problem", "import"), args, "/problems/import",
                         {{"file", args.get("file")}});
}

int cmdUploadTestdata(Runtime& rt, const Args& args) {
    std::vector<std::pair<std::string, std::string>> files;
    for (const auto& path : args.all("file")) files.emplace_back("files", path);
    if (files.empty()) throw std::runtime_error("请至少指定一个 --file");
    return sendMultipart(rt, *findCommand("problem", "testdata-upload"), args,
                         "/problems/" + args.get("id") + "/testdata", files);
}

int cmdUploadTestdataZip(Runtime& rt, const Args& args) {
    return sendMultipart(rt, *findCommand("problem", "testdata-zip"), args,
                         "/problems/" + args.get("id") + "/testdata-zip", {{"file", args.get("file")}});
}

int cmdUploadFile(Runtime& rt, const Args& args) {
    return sendMultipart(rt, *findCommand("upload", "create"), args, "/uploads", {{"file", args.get("file")}});
}

int cmdUploadMod(Runtime& rt, const Args& args) {
    return sendMultipart(rt, *findCommand("mod", "upload"), args, "/mods/upload", {{"file", args.get("file")}});
}

// ---------- 站点 / 配置 ----------

int cmdSiteList(Runtime& rt, const Args& args) {
    if (rt.config.sites.empty()) {
        std::cout << "（尚未配置任何站点）\n";
        return 0;
    }
    for (const auto& [name, site] : rt.config.sites) {
        const bool isDefault = name == rt.config.default_site;
        std::cout << (isDefault ? "* " : "  ") << name << "  " << site.base_url;
        if (isDefault) std::cout << "  [默认]";

        auto it = rt.credentials.sites.find(site.base_url);
        if (it != rt.credentials.sites.end() && !it->second.personal_token.empty()) {
            std::cout << "  [私人令牌]";
        } else {
            std::cout << "  [未配置令牌]";
        }
        std::cout << "\n";
    }
    return 0;
}

int cmdSiteAdd(Runtime& rt, const Args& args) {
    const std::string name = args.get("name");
    const std::string token = trim(args.get("token"));
    if (token.empty()) throw std::runtime_error("--token 不能为空");

    SiteConfig site;
    site.name = name;
    site.base_url = normalizeBaseUrl(args.get("url"));
    site.default_language = args.get("default-language", "cpp");

    rt.config.sites[name] = site;
    if (rt.config.default_site.empty()) rt.config.default_site = name;
    saveConfig(rt.configPath, rt.config);

    // 令牌按规范化服务端地址单独存储，因此 `--site <name>` 与 `--site <url>` 都能命中同一份令牌。
    rt.credentials.sites[site.base_url].personal_token = token;
    saveCredentials(rt.credentialsPath, rt.credentials);

    std::cout << "已添加站点 `" << name << "`: " << site.base_url << "\n";
    std::cout << "已保存私人令牌: " << masked(token) << "\n";
    if (rt.config.default_site == name) std::cout << "已设为默认站点。\n";
    return 0;
}

int cmdSiteRemove(Runtime& rt, const Args& args) {
    const std::string name = args.get("name");
    auto siteIt = rt.config.sites.find(name);
    if (siteIt == rt.config.sites.end()) throw std::runtime_error("站点不存在: " + name);
    const std::string baseUrl = siteIt->second.base_url;

    if (rt.config.default_site == name) {
        rt.config.default_site = "";
        for (const auto& [otherName, _] : rt.config.sites) {
            if (otherName == name) continue;
            rt.config.default_site = otherName;
            break;
        }
    }
    rt.config.sites.erase(name);
    rt.credentials.sites.erase(baseUrl);
    saveConfig(rt.configPath, rt.config);
    rt.persistCredentials();
    std::cout << "已删除站点 `" << name << "`。\n";
    return 0;
}

int cmdSiteUse(Runtime& rt, const Args& args) {
    const std::string name = args.get("name");
    if (rt.config.sites.count(name) == 0) throw std::runtime_error("站点不存在: " + name);
    rt.config.default_site = name;
    saveConfig(rt.configPath, rt.config);
    std::cout << "默认站点已设置为 `" << name << "`。\n";
    return 0;
}

int cmdSiteShow(Runtime& rt, const Args& args) {
    const SiteConfig site = resolveSite(rt.config, rt.opts.site);
    std::cout << "当前站点: " << site.name << "\n";
    std::cout << "地址: " << site.base_url << "\n";
    std::cout << "默认语言: " << site.default_language << "\n";
    std::cout << "超时: " << site.timeout_ms << " ms\n";
    if (!rt.config.default_site.empty()) std::cout << "配置默认站点: " << rt.config.default_site << "\n";
    return 0;
}

int cmdConfigShow(Runtime& rt, const Args& args) {
    std::cout << readTextFile(rt.configPath) << "\n";
    return 0;
}

int cmdConfigPath(Runtime& rt, const Args& args) {
    std::cout << "配置文件: " << rt.configPath << "\n";
    std::cout << "凭证文件: " << rt.credentialsPath << "（已加密）\n";
    const std::string keySource = masterKeySource(fs::path(rt.configPath).parent_path().string());
    std::cout << "主密钥: " << (keySource.empty() ? "尚未生成（首次保存凭据时创建）" : keySource) << "\n";
    std::cout << "系统凭据库: " << systemKeyringName() << "\n";
    return 0;
}

// ================= Runtime =================

void Runtime::persistCredentials() { saveCredentials(credentialsPath, credentials); }

ApiResponse Runtime::requestJson(const std::string& method, const std::string& path,
                                 const std::vector<std::pair<std::string, std::string>>& query,
                                 const nlohmann::json* body, bool attachAuth) {
    ApiCall call;
    call.method = method;
    call.path = path;
    call.query = query;
    call.attachAuth = attachAuth;
    if (body != nullptr && !body->is_null()) {
        call.body = RequestBody::fromMemory(body->dump());
        call.contentType = "application/json";
    }
    return api->call(call);
}

// ================= api（直接请求任意接口，类似 gh api） =================

namespace {

const std::set<std::string>& httpMethods() {
    static const std::set<std::string> kMethods = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"};
    return kMethods;
}

std::string toUpper(std::string value) {
    for (char& c : value) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return value;
}

// 把用户输入的路径规范成站点 base_url 之后的相对路径：
// /auth/tokeninfo、auth/tokeninfo、/api/v1/auth/tokeninfo 都映射到 /auth/tokeninfo。
std::string normalizeApiPath(const std::string& raw) {
    std::string path = trim(raw);
    if (path.empty()) throw std::runtime_error("api 需要指定接口路径");
    if (looksLikeUrl(path)) {
        throw std::runtime_error("api 只接受站点相对路径（例如 /auth/tokeninfo）；切换站点请使用 --site");
    }
    while (!path.empty() && path.front() == '/') path.erase(0, 1);
    if (path.rfind("api/v1/", 0) == 0) path.erase(0, 7);
    else if (path == "api/v1") path.clear();
    if (path.empty()) throw std::runtime_error("api 需要指定接口路径");
    return "/" + path;
}

std::pair<std::string, std::string> parseField(const std::string& raw, const std::string& flagName) {
    const std::size_t eq = raw.find('=');
    if (eq == std::string::npos || eq == 0) {
        throw std::runtime_error("选项 " + flagName + " 需要 key=value 形式: " + raw);
    }
    return {trim(raw.substr(0, eq)), raw.substr(eq + 1)};
}

std::pair<std::string, std::string> parseHeader(const std::string& raw) {
    const std::size_t colon = raw.find(':');
    if (colon == std::string::npos || colon == 0) {
        throw std::runtime_error("选项 -H/--header 需要 \"名称: 值\" 形式: " + raw);
    }
    return {trim(raw.substr(0, colon)), trim(raw.substr(colon + 1))};
}

// -f/--field 的值优先按 JSON 解析，解析失败则按普通字符串处理。
json parseTypedValue(const std::string& value) {
    if (value.empty()) return std::string();
    try {
        return json::parse(value);
    } catch (const std::exception&) {
        return value;
    }
}

// ---------- 内置 jq 子集 ----------
// 支持：字段访问 .a.b、数组迭代 []、管道 |、对象构造 {k, k2: 表达式}、字面量。

std::vector<std::string> jqSplitTopLevel(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::string current;
    int depth = 0;
    bool inString = false;
    char quote = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            current.push_back(c);
            if (c == '\\' && i + 1 < text.size()) {
                current.push_back(text[++i]);
                continue;
            }
            if (c == quote) inString = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inString = true;
            quote = c;
            current.push_back(c);
            continue;
        }
        if (c == '(' || c == '[' || c == '{') ++depth;
        if (c == ')' || c == ']' || c == '}') --depth;
        if (c == separator && depth == 0) {
            parts.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(c);
    }
    parts.push_back(current);
    return parts;
}

std::size_t jqFindTopLevel(const std::string& text, char needle) {
    int depth = 0;
    bool inString = false;
    char quote = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (c == '\\') {
                ++i;
                continue;
            }
            if (c == quote) inString = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inString = true;
            quote = c;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') ++depth;
        if (c == ')' || c == ']' || c == '}') --depth;
        if (c == needle && depth == 0) return i;
    }
    return std::string::npos;
}

struct JqSegment {
    std::string key;      // 空表示当前值本身
    bool iterate = false; // 段后是否跟随 []
};

std::vector<JqSegment> jqParsePath(const std::string& text) {
    if (text.empty() || text.front() != '.') throw std::runtime_error("jq 路径需以 . 开头: " + text);
    std::vector<JqSegment> segments;
    std::size_t i = 1;
    while (i < text.size()) {
        if (text[i] == '.') {
            ++i;
            continue;
        }
        std::string key;
        while (i < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            if (std::isalnum(c) || text[i] == '_' || text[i] == '-') {
                key.push_back(text[i]);
                ++i;
            } else {
                break;
            }
        }
        bool iterate = false;
        while (i + 1 < text.size() && text[i] == '[' && text[i + 1] == ']') {
            iterate = true;
            i += 2;
        }
        if (key.empty() && !iterate) {
            throw std::runtime_error("无法解析的 jq 路径: " + text);
        }
        segments.push_back({key, iterate});
    }
    return segments;
}

std::vector<json> jqApplyPath(const std::vector<json>& input, const std::vector<JqSegment>& path) {
    std::vector<json> current = input;
    for (const auto& segment : path) {
        std::vector<json> next;
        for (const auto& value : current) {
            json target = value;
            if (!segment.key.empty()) {
                if (target.is_object() && target.contains(segment.key)) {
                    target = target[segment.key];
                } else {
                    target = nullptr;
                }
            }
            if (!segment.iterate) {
                next.push_back(target);
            } else if (target.is_array()) {
                for (const auto& item : target) next.push_back(item);
            } else if (target.is_object()) {
                for (auto it = target.begin(); it != target.end(); ++it) next.push_back(it.value());
            } else {
                next.push_back(target);
            }
        }
        current = next;
    }
    return current;
}

std::vector<json> jqEval(const std::string& expression, const std::vector<json>& input);

std::vector<json> jqEvalStage(const std::string& rawStage, const std::vector<json>& input) {
    const std::string stage = trim(rawStage);
    if (stage.empty() || stage == ".") return input;

    if (stage.front() == '.') {
        return jqApplyPath(input, jqParsePath(stage));
    }

    if (stage.front() == '{' && stage.back() == '}') {
        const std::string inner = stage.substr(1, stage.size() - 2);
        std::vector<std::pair<std::string, std::string>> members;
        for (const auto& rawPart : jqSplitTopLevel(inner, ',')) {
            const std::string part = trim(rawPart);
            if (part.empty()) continue;
            const std::size_t colon = jqFindTopLevel(part, ':');
            if (colon == std::string::npos) {
                members.emplace_back(part, std::string());
            } else {
                members.emplace_back(trim(part.substr(0, colon)), trim(part.substr(colon + 1)));
            }
        }

        std::vector<json> out;
        for (const auto& value : input) {
            std::vector<json> combinations{json::object()};
            for (const auto& [key, subexpr] : members) {
                const std::vector<json> values =
                    subexpr.empty() ? jqApplyPath({value}, jqParsePath("." + key)) : jqEval(subexpr, {value});
                std::vector<json> expanded;
                for (const auto& base : combinations) {
                    for (const auto& item : values) {
                        json copy = base;
                        copy[key] = item;
                        expanded.push_back(copy);
                    }
                }
                combinations = expanded;
            }
            for (const auto& item : combinations) out.push_back(item);
        }
        return out;
    }

    try {
        return {json::parse(stage)};
    } catch (const std::exception&) {
        throw std::runtime_error("不支持的 jq 表达式: " + stage);
    }
}

std::vector<json> jqEval(const std::string& expression, const std::vector<json>& input) {
    std::vector<json> current = input;
    for (const auto& stage : jqSplitTopLevel(expression, '|')) {
        current = jqEvalStage(stage, current);
    }
    return current;
}

json applyJq(const std::string& expression, const json& root) {
    const std::vector<json> result = jqEval(expression, {root});
    if (result.size() == 1) return result.front();
    json array = json::array();
    for (const auto& item : result) array.push_back(item);
    return array;
}

}  // namespace

int runApiCommand(Runtime& rt, const Invocation& inv) {
    std::string method;
    std::string rawPath;
    bool methodExplicit = false;
    std::vector<std::pair<std::string, std::string>> rawFields;
    std::vector<std::pair<std::string, std::string>> typedFields;
    std::vector<std::pair<std::string, std::string>> headers;

    // words[0] 是 "api"；其后第一个词允许是 HTTP 方法（noldoj api POST /problems）。
    std::vector<std::string> words(inv.words.begin() + 1, inv.words.end());
    std::size_t wordIndex = 0;
    if (words.size() >= 2 && httpMethods().count(toUpper(words[0])) > 0) {
        method = toUpper(words[0]);
        methodExplicit = true;
        wordIndex = 1;
    }
    if (wordIndex < words.size()) rawPath = words[wordIndex++];
    if (wordIndex < words.size()) {
        throw std::runtime_error("api 只接受一个路径参数，多余参数: " + words[wordIndex]);
    }

    for (const auto& [name, value] : inv.commandFlags) {
        if (name == "method") {
            const std::string normalized = toUpper(trim(value));
            if (httpMethods().count(normalized) == 0) {
                throw std::runtime_error("不支持的 HTTP 方法: " + value);
            }
            method = normalized;
            methodExplicit = true;
        } else if (name == "raw-field") {
            rawFields.push_back(parseField(value, "--raw-field"));
        } else if (name == "field") {
            typedFields.push_back(parseField(value, "--field"));
        } else if (name == "header") {
            headers.push_back(parseHeader(value));
        } else {
            throw std::runtime_error(
                "未知选项 --" + name +
                "；api 支持 --method/-X、--field/-f、--raw-field/-F、--header/-H、--input、--paginate、--jq、--include/-i");
        }
    }

    const std::string path = normalizeApiPath(rawPath);
    const bool hasInput = rt.opts.inputSet;

    if (hasInput && (!rawFields.empty() || !typedFields.empty())) {
        throw std::runtime_error("--input 不能与 -f/-F 字段选项同时使用");
    }
    if (hasInput && (!rt.opts.bodyJson.empty() || !rt.opts.bodyJsonFile.empty())) {
        throw std::runtime_error("--input 不能与 --body-json/--body-json-file 同时使用");
    }

    if (method.empty()) {
        const bool hasPayload = hasInput || !rawFields.empty() || !typedFields.empty() ||
                                !rt.opts.bodyJson.empty() || !rt.opts.bodyJsonFile.empty();
        method = hasPayload ? "POST" : "GET";
    }
    // --paginate 面向列表接口：未显式指定方法时按 GET 处理。
    if (rt.opts.paginate && !methodExplicit) method = "GET";

    // GET/HEAD/DELETE/OPTIONS 的字段作为查询参数，其余方法作为 JSON 请求体。
    const bool useQuery = method == "GET" || method == "HEAD" || method == "DELETE" || method == "OPTIONS";
    std::vector<std::pair<std::string, std::string>> query;
    json body = json::object();
    bool hasBody = false;

    for (const auto& [key, value] : rawFields) {
        if (useQuery) {
            query.emplace_back(key, value);
        } else {
            body[key] = value;
            hasBody = true;
        }
    }
    for (const auto& [key, value] : typedFields) {
        const json parsed = parseTypedValue(value);
        if (useQuery) {
            query.emplace_back(key, parsed.is_string() ? parsed.get<std::string>() : parsed.dump());
        } else {
            body[key] = parsed;
            hasBody = true;
        }
    }

    const auto mergeJsonObject = [&body, &hasBody](const std::string& text, const std::string& flagName) {
        json extra;
        try {
            extra = json::parse(text);
        } catch (const std::exception& e) {
            throw std::runtime_error(flagName + " 不是合法 JSON: " + std::string(e.what()));
        }
        if (!extra.is_object()) throw std::runtime_error(flagName + " 必须是 JSON 对象");
        for (auto it = extra.begin(); it != extra.end(); ++it) body[it.key()] = it.value();
        hasBody = true;
    };
    if (!rt.opts.bodyJson.empty()) mergeJsonObject(rt.opts.bodyJson, "--body-json");
    if (!rt.opts.bodyJsonFile.empty()) mergeJsonObject(readTextFile(rt.opts.bodyJsonFile), "--body-json-file");

    ApiCall call;
    call.method = method;
    call.path = path;
    call.query = query;
    call.attachAuth = true;
    call.extraHeaders = headers;

    if (hasInput) {
        const std::string raw = readInputPayload(rt.opts.input);
        call.body = RequestBody::fromMemory(raw);
        bool isJson = false;
        try {
            const json parsed = json::parse(raw);
            (void)parsed;
            isJson = true;
        } catch (const std::exception&) {
        }
        call.contentType = isJson ? "application/json" : "application/octet-stream";
    } else if (hasBody) {
        call.body = RequestBody::fromMemory(body.dump());
        call.contentType = "application/json";
    }

    CommandSpec spec;
    spec.group = "api";
    spec.method = method;
    spec.path = path;
    spec.auth = AuthMode::Required;
    const Args emptyArgs;

    const auto printHeaders = [](const ApiResponse& response) {
        std::cout << response.rawHeaders;
        if (!response.rawHeaders.empty() && response.rawHeaders.back() != '\n') std::cout << "\n";
        std::cout << "\n";
    };

    const auto renderResult = [&rt, &spec, &emptyArgs](const json& value) {
        ApiResponse result;
        result.status = 200;
        result.isJson = true;
        result.data = value;
        result.rawBody = value.dump();
        return render(rt, spec, emptyArgs, result);
    };

    if (!rt.opts.paginate) {
        const ApiResponse response = rt.api->call(call);
        if (rt.opts.includeHeaders) printHeaders(response);
        if (rt.opts.jq.empty()) return render(rt, spec, emptyArgs, response);
        if (response.status < 200 || response.status >= 300) return printError(response);
        if (!response.isJson) throw std::runtime_error("响应不是 JSON，无法使用 --jq");
        return renderResult(applyJq(rt.opts.jq, response.data));
    }

    if (method != "GET") throw std::runtime_error("--paginate 仅支持 GET 请求");

    long long page = 1;
    for (const auto& entry : call.query) {
        if (entry.first != "page") continue;
        try {
            const long long start = std::stoll(entry.second);
            if (start > 0) page = start;
        } catch (const std::exception&) {
        }
    }

    json aggregated = json::array();
    json firstData;
    bool paginated = false;
    bool firstPage = true;
    std::string previousBody;
    long long collected = 0;

    for (int guard = 0; guard < 1000; ++guard) {
        bool hasPageParam = false;
        for (auto& entry : call.query) {
            if (entry.first == "page") {
                entry.second = std::to_string(page);
                hasPageParam = true;
            }
        }
        if (!hasPageParam) call.query.emplace_back("page", std::to_string(page));

        const ApiResponse response = rt.api->call(call);
        if (rt.opts.includeHeaders && firstPage) printHeaders(response);
        if (response.status < 200 || response.status >= 300) return printError(response);
        if (!response.isJson) throw std::runtime_error("--paginate 需要 JSON 响应");

        const json& data = response.data;
        if (firstPage) firstData = data;
        firstPage = false;

        // 在响应中定位条目数组：优先常见字段名，否则取第一个数组字段。
        json items = json::array();
        bool hasArray = false;
        if (data.is_array()) {
            items = data;
            hasArray = true;
        } else if (data.is_object()) {
            for (const char* key : {"data", "items", "list", "records", "results", "rows"}) {
                if (data.contains(key) && data[key].is_array()) {
                    items = data[key];
                    hasArray = true;
                    break;
                }
            }
            if (!hasArray) {
                for (auto it = data.begin(); it != data.end(); ++it) {
                    if (it.value().is_array()) {
                        items = it.value();
                        hasArray = true;
                        break;
                    }
                }
            }
        }
        if (!hasArray) throw std::runtime_error("--paginate 未能在响应中找到数组字段");

        long long responsePage = 0;
        long long pageSize = 0;
        long long total = 0;
        bool hasPage = false;
        bool hasPageSize = false;
        bool hasTotal = false;
        if (data.is_object()) {
            const auto readNumber = [&data](std::initializer_list<const char*> keys, long long* out) {
                for (const char* key : keys) {
                    if (data.contains(key) && data[key].is_number()) {
                        *out = data[key].get<long long>();
                        return true;
                    }
                }
                return false;
            };
            hasPage = readNumber({"page", "currentPage", "current_page"}, &responsePage);
            hasPageSize = readNumber({"pageSize", "page_size", "limit", "perPage", "per_page"}, &pageSize);
            hasTotal = readNumber({"total", "totalCount", "total_count", "count"}, &total);
        }
        bool hasNext = false;
        bool hasNextFlag = false;
        if (data.is_object()) {
            for (const char* key : {"hasNext", "has_next", "hasMore", "has_more"}) {
                if (data.contains(key) && data[key].is_boolean()) {
                    hasNext = data[key].get<bool>();
                    hasNextFlag = true;
                    break;
                }
            }
        }

        const bool thisPaginated = hasPage || hasPageSize || hasTotal || hasNextFlag;
        paginated = paginated || thisPaginated;

        for (const auto& item : items) aggregated.push_back(item);
        collected += static_cast<long long>(items.size());

        if (!thisPaginated) break;  // 接口不分页：等同单次请求
        if (items.empty()) break;
        if (hasTotal && collected >= total) break;
        if (hasPageSize && static_cast<long long>(items.size()) < pageSize) break;
        if (hasNextFlag && !hasNext) break;
        if (response.rawBody == previousBody) break;  // 服务端忽略 page 参数，避免死循环
        previousBody = response.rawBody;

        page = hasPage ? responsePage + 1 : page + 1;
    }

    const json result = paginated ? aggregated : firstData;
    if (rt.opts.jq.empty()) return renderResult(result);
    return renderResult(applyJq(rt.opts.jq, result));
}

// ================= 入口 =================

int run(int argc, char** argv) {
    try {
        Invocation inv = parseInvocation(argc, argv);

        if (inv.version) {
            std::cout << "noldoj-cli " << NOLDOJ_VERSION << "\n";
            return 0;
        }

        if (inv.words.empty()) {
            printGroups();
            return inv.help ? 0 : 1;
        }

        if (inv.words[0] == "help") {
            printHelp(inv.words.size() > 1 ? inv.words[1] : "");
            return 0;
        }

        if (inv.words[0] == "api") {
            if (inv.help || inv.words.size() == 1) {
                printHelp("api");
                return inv.help ? 0 : 1;
            }
            Runtime rt = buildRuntime(inv.opts, true);
            return runApiCommand(rt, inv);
        }

        if (inv.opts.paginate || !inv.opts.jq.empty()) {
            throw std::runtime_error("--paginate 与 --jq 仅用于 noldoj api");
        }

        if (inv.words.size() < 2) {
            printHelp(inv.words[0]);
            return 0;
        }

        const CommandSpec* spec = findCommand(inv.words[0], inv.words.size() > 1 ? inv.words[1] : "");
        if (spec == nullptr) {
            const std::string group = inv.words[0];
            const std::string command = inv.words.size() > 1 ? inv.words[1] : "";
            std::cerr << "未知命令: " << group << (command.empty() ? "" : " " + command) << "\n\n";
            printHelp(group);
            return 1;
        }

        if (inv.help) {
            printHelp(spec->group);
            return 0;
        }

        if (isSessionOnlyCommand(spec->group, spec->name)) {
            std::cerr << "错误: `" << spec->group << " " << spec->name
                      << "` 仅允许登录会话（JWT）调用，私人令牌无法使用；请在网页端完成该操作。\n";
            return 1;
        }

        const bool needSite = !(spec->group == "site" || spec->group == "config");
        Runtime rt = buildRuntime(inv.opts, needSite);
        Args args = parseCommandFlags(*spec, inv, inv.opts.inputSet || !inv.opts.bodyJson.empty() ||
                                                   !inv.opts.bodyJsonFile.empty());

        if (spec->handler != nullptr) return spec->handler(rt, args);
        return runGeneric(rt, *spec, args);
    } catch (const std::exception& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    }
}

}  // namespace noldoj::cli
