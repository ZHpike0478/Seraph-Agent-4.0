#define NOMINMAX
#include "hermes/orca_computer_provider.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hermes {
namespace {

using Json = nlohmann::json;
using Arguments = std::vector<std::wstring>;
constexpr std::size_t kMaxOutputBytes = 4U * 1024U * 1024U;
constexpr std::size_t kMaxTextBytes = 8192U;
constexpr std::chrono::seconds kProcessTimeout{30};

std::wstring to_wide(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                         value.data(),
                                         static_cast<int>(value.size()),
                                         nullptr, 0);
    if (size <= 0) {
        throw std::invalid_argument("computer argument is not valid UTF-8");
    }
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(),
                            size) != size) {
        throw std::runtime_error("convert computer argument to Windows text");
    }
    return result;
}

void add_option(Arguments& command, std::string_view name,
                std::string_view value) {
    command.push_back(to_wide(name));
    command.push_back(to_wide(value));
}

void require_only(const Json& arguments,
                  std::initializer_list<std::string_view> names) {
    for (auto iterator = arguments.begin(); iterator != arguments.end();
         ++iterator) {
        if (std::find(names.begin(), names.end(), iterator.key()) == names.end()) {
            throw std::invalid_argument("computer arguments contain an unsupported property");
        }
    }
}

std::string required_string(const Json& arguments, std::string_view key,
                            std::size_t maximum, bool allow_empty = false) {
    if (!arguments.contains(key) || !arguments[key].is_string()) {
        throw std::invalid_argument(std::string(key) + " must be a string");
    }
    const std::string value = arguments[key].get<std::string>();
    if ((!allow_empty && value.empty()) || value.size() > maximum ||
        value.find('\0') != std::string::npos) {
        throw std::invalid_argument(std::string(key) + " is invalid");
    }
    return value;
}

std::string optional_string(const Json& arguments, std::string_view key,
                            std::size_t maximum) {
    if (!arguments.contains(key)) {
        return {};
    }
    return required_string(arguments, key, maximum);
}

long long required_integer(const Json& arguments, std::string_view key) {
    if (!arguments.contains(key) || !arguments[key].is_number_integer()) {
        throw std::invalid_argument(std::string(key) + " must be an integer");
    }
    const long long value = arguments[key].get<long long>();
    if (value < 0 || value > 100000) {
        throw std::invalid_argument(std::string(key) + " is outside 0..100000");
    }
    return value;
}

void append_app(Arguments& command, const Json& arguments) {
    add_option(command, "--app", required_string(arguments, "app", 128U));
}

void append_window(Arguments& command, const Json& arguments) {
    if (arguments.contains("window_id") && arguments.contains("window_index")) {
        throw std::invalid_argument("select either window_id or window_index");
    }
    if (arguments.contains("window_id")) {
        add_option(command, "--window-id",
                   required_string(arguments, "window_id", 128U));
    } else if (arguments.contains("window_index")) {
        add_option(command, "--window-index",
                   std::to_string(required_integer(arguments, "window_index")));
    }
}

Arguments build_read_command(std::string_view operation, const Json& arguments) {
    Arguments command{L"computer"};
    if (operation == "list-apps") {
        require_only(arguments, {});
        command.push_back(L"list-apps");
    } else if (operation == "list-windows") {
        require_only(arguments, {"app"});
        command.push_back(L"list-windows");
        append_app(command, arguments);
    } else if (operation == "get-app-state" || operation == "restore-window") {
        require_only(arguments, {"app", "window_id", "window_index"});
        command.push_back(L"get-app-state");
        append_app(command, arguments);
        append_window(command, arguments);
        if (operation == "restore-window") {
            command.push_back(L"--restore-window");
        }
    } else {
        throw std::invalid_argument("operation is not a read-only computer command");
    }
    command.push_back(L"--json");
    return command;
}

Arguments build_click_command(const Json& arguments) {
    require_only(arguments, {"app", "element_index", "x", "y", "modifiers",
                             "mouse_button", "window_id", "window_index"});
    Arguments command{L"computer", L"click"};
    append_app(command, arguments);
    append_window(command, arguments);
    const bool element = arguments.contains("element_index");
    const bool coordinates = arguments.contains("x") || arguments.contains("y");
    if (element == coordinates) {
        throw std::invalid_argument(
            "click requires an element_index or both x and y coordinates");
    }
    if (element) {
        add_option(command, "--element-index",
                   std::to_string(required_integer(arguments, "element_index")));
    } else {
        if (!arguments.contains("x") || !arguments.contains("y")) {
            throw std::invalid_argument("click coordinates require both x and y");
        }
        add_option(command, "--x", std::to_string(required_integer(arguments, "x")));
        add_option(command, "--y", std::to_string(required_integer(arguments, "y")));
    }
    const std::string modifiers = optional_string(arguments, "modifiers", 64U);
    const std::string button = optional_string(arguments, "mouse_button", 16U);
    if (!modifiers.empty()) {
        add_option(command, "--modifiers", modifiers);
    }
    if (!button.empty()) {
        add_option(command, "--mouse-button", button);
    }
    command.push_back(L"--json");
    return command;
}

Arguments build_element_command(std::string_view operation,
                               const Json& arguments, std::string& input) {
    const std::string app = required_string(arguments, "app", 128U);
    Arguments command{L"computer"};
    if (operation == "perform-secondary-action") {
        require_only(arguments, {"app", "element_index", "action",
                                 "window_id", "window_index"});
        command.push_back(L"perform-secondary-action");
        add_option(command, "--app", app);
        append_window(command, arguments);
        add_option(command, "--element-index",
                   std::to_string(required_integer(arguments, "element_index")));
        add_option(command, "--action",
                   required_string(arguments, "action", 128U));
    } else if (operation == "set-value") {
        require_only(arguments, {"app", "element_index", "value",
                                 "window_id", "window_index"});
        command.push_back(L"set-value");
        add_option(command, "--app", app);
        append_window(command, arguments);
        add_option(command, "--element-index",
                   std::to_string(required_integer(arguments, "element_index")));
        input = required_string(arguments, "value", kMaxTextBytes, true);
        command.push_back(L"--value-stdin");
    } else {
        throw std::invalid_argument("operation is not an element computer command");
    }
    command.push_back(L"--json");
    return command;
}

Arguments build_text_command(std::string_view operation, const Json& arguments,
                             std::string& input) {
    require_only(arguments, {"app", "text"});
    const std::string app = required_string(arguments, "app", 128U);
    input = required_string(arguments, "text", kMaxTextBytes);
    Arguments command{L"computer"};
    if (operation == "type-text") {
        command.push_back(L"type-text");
        command.push_back(L"--text-stdin");
    } else {
        command.push_back(L"paste-text");
        command.push_back(L"--text-stdin");
    }
    add_option(command, "--app", app);
    command.push_back(L"--json");
    return command;
}

Arguments build_key_command(std::string_view operation, const Json& arguments) {
    require_only(arguments, {"app", "key"});
    Arguments command{L"computer"};
    command.push_back(operation == "hotkey" ? L"hotkey" : L"press-key");
    append_app(command, arguments);
    add_option(command, "--key", required_string(arguments, "key", 64U));
    command.push_back(L"--json");
    return command;
}

Arguments build_scroll_command(const Json& arguments) {
    require_only(arguments, {"app", "element_index", "x", "y", "direction"});
    Arguments command{L"computer", L"scroll"};
    append_app(command, arguments);
    const bool element = arguments.contains("element_index");
    const bool coordinates = arguments.contains("x") || arguments.contains("y");
    if (element == coordinates) {
        throw std::invalid_argument(
            "scroll requires an element_index or both x and y coordinates");
    }
    if (element) {
        add_option(command, "--element-index",
                   std::to_string(required_integer(arguments, "element_index")));
    } else {
        if (!arguments.contains("x") || !arguments.contains("y")) {
            throw std::invalid_argument("scroll coordinates require both x and y");
        }
        add_option(command, "--x", std::to_string(required_integer(arguments, "x")));
        add_option(command, "--y", std::to_string(required_integer(arguments, "y")));
    }
    const std::string direction = required_string(arguments, "direction", 8U);
    if (direction != "up" && direction != "down") {
        throw std::invalid_argument("scroll direction must be up or down");
    }
    add_option(command, "--direction", direction);
    command.push_back(L"--json");
    return command;
}

Arguments build_drag_command(const Json& arguments) {
    require_only(arguments, {"app", "from_element_index", "to_element_index",
                             "from_x", "from_y", "to_x", "to_y"});
    Arguments command{L"computer", L"drag"};
    append_app(command, arguments);
    const bool elements = arguments.contains("from_element_index") ||
                          arguments.contains("to_element_index");
    const bool coordinates = arguments.contains("from_x") ||
                             arguments.contains("from_y") ||
                             arguments.contains("to_x") ||
                             arguments.contains("to_y");
    if (elements == coordinates) {
        throw std::invalid_argument(
            "drag requires two element indexes or four coordinates");
    }
    if (elements) {
        add_option(command, "--from-element-index",
                   std::to_string(required_integer(arguments, "from_element_index")));
        add_option(command, "--to-element-index",
                   std::to_string(required_integer(arguments, "to_element_index")));
    } else {
        for (const std::string_view name : {"from_x", "from_y", "to_x", "to_y"}) {
            add_option(command, "--" + std::string(name),
                       std::to_string(required_integer(arguments, name)));
        }
    }
    command.push_back(L"--json");
    return command;
}

std::wstring quote_argument(std::wstring_view value) {
    std::wstring quoted{L"\""};
    std::size_t slashes = 0U;
    for (const wchar_t ch : value) {
        if (ch == L'\\') {
            ++slashes;
        } else if (ch == L'"') {
            quoted.append(slashes * 2U + 1U, L'\\');
            quoted.push_back(ch);
            slashes = 0U;
        } else {
            quoted.append(slashes, L'\\');
            quoted.push_back(ch);
            slashes = 0U;
        }
    }
    quoted.append(slashes * 2U, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

std::wstring resolve_executable() {
    const wchar_t* configured = _wgetenv(L"ORCA_CLI_COMMAND");
    const std::wstring command =
        configured == nullptr || *configured == L'\0' ? L"orca" : configured;
    if (command.find_first_of(L"\r\n\"") != std::wstring::npos) {
        throw std::runtime_error("ORCA_CLI_COMMAND must name one executable");
    }
    std::array<wchar_t, 32768> path{};
    const DWORD length =
        SearchPathW(nullptr, command.c_str(), L".exe",
                    static_cast<DWORD>(path.size()), path.data(), nullptr);
    if (length == 0U || length >= path.size()) {
        throw std::runtime_error("could not find the configured Orca executable");
    }
    return std::wstring(path.data(), length);
}

std::wstring make_command_line(const std::wstring& executable,
                               const Arguments& arguments) {
    std::wstring command = quote_argument(executable);
    for (const std::wstring& argument : arguments) {
        command.push_back(L' ');
        command.append(quote_argument(argument));
    }
    return command;
}

class Handle {
public:
    explicit Handle(HANDLE handle = nullptr) : handle_(handle) {}
    ~Handle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : handle_(other.release()) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }
    [[nodiscard]] HANDLE get() const {
        return handle_;
    }
    [[nodiscard]] HANDLE release() {
        const HANDLE handle = handle_;
        handle_ = nullptr;
        return handle;
    }

private:
    void reset(HANDLE next) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = next;
    }

    HANDLE handle_;
};

void create_pipes(Handle& input_read, Handle& input_write, Handle& output_read,
                 Handle& output_write) {
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE raw_input_read = nullptr;
    HANDLE raw_input_write = nullptr;
    HANDLE raw_output_read = nullptr;
    HANDLE raw_output_write = nullptr;
    if (!CreatePipe(&raw_input_read, &raw_input_write, &security, 0U)) {
        throw std::runtime_error("create Orca process pipes");
    }
    input_read = Handle(raw_input_read);
    input_write = Handle(raw_input_write);
    if (!CreatePipe(&raw_output_read, &raw_output_write, &security, 0U)) {
        throw std::runtime_error("create Orca process pipes");
    }
    output_read = Handle(raw_output_read);
    output_write = Handle(raw_output_write);
    if (!SetHandleInformation(input_write.get(), HANDLE_FLAG_INHERIT, 0U) ||
        !SetHandleInformation(output_read.get(), HANDLE_FLAG_INHERIT, 0U)) {
        throw std::runtime_error("secure Orca process pipes");
    }
}

void write_stdin(HANDLE pipe, std::string input) {
    std::size_t offset = 0U;
    while (offset < input.size()) {
        const DWORD amount = static_cast<DWORD>(
            std::min<std::size_t>(input.size() - offset, 16384U));
        DWORD written = 0U;
        if (!WriteFile(pipe, input.data() + offset, amount, &written, nullptr) ||
            written == 0U) {
            break;
        }
        offset += written;
    }
    CloseHandle(pipe);
}

std::string read_process_output(HANDLE process, HANDLE pipe) {
    std::string output;
    std::array<char, 16384> buffer{};
    const auto deadline = std::chrono::steady_clock::now() + kProcessTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        DWORD available = 0U;
        if (!PeekNamedPipe(pipe, nullptr, 0U, nullptr, &available, nullptr)) {
            break;
        }
        if (available > 0U) {
            DWORD received = 0U;
            const DWORD amount = std::min<DWORD>(
                available, static_cast<DWORD>(buffer.size()));
            if (!ReadFile(pipe, buffer.data(), amount, &received, nullptr) ||
                received == 0U) {
                break;
            }
            if (received > kMaxOutputBytes -
                               std::min(output.size(), kMaxOutputBytes)) {
                TerminateProcess(process, 1U);
                throw std::runtime_error("Orca output exceeded the 4 MiB limit");
            }
            output.append(buffer.data(), received);
            continue;
        }
        const DWORD wait_result = WaitForSingleObject(process, 50U);
        if (wait_result == WAIT_OBJECT_0) {
            continue;
        }
        if (wait_result != WAIT_TIMEOUT) {
            throw std::runtime_error("wait for Orca process");
        }
    }
    if (WaitForSingleObject(process, 0U) != WAIT_OBJECT_0) {
        TerminateProcess(process, 1U);
        WaitForSingleObject(process, 5000U);
        throw std::runtime_error("Orca command exceeded the 30 second timeout");
    }
    for (;;) {
        DWORD available = 0U;
        if (!PeekNamedPipe(pipe, nullptr, 0U, nullptr, &available, nullptr) ||
            available == 0U) {
            break;
        }
        DWORD received = 0U;
        const DWORD amount = std::min<DWORD>(
            available, static_cast<DWORD>(buffer.size()));
        if (!ReadFile(pipe, buffer.data(), amount, &received, nullptr) ||
            received == 0U) {
            break;
        }
        if (received > kMaxOutputBytes -
                           std::min(output.size(), kMaxOutputBytes)) {
            throw std::runtime_error("Orca output exceeded the 4 MiB limit");
        }
        output.append(buffer.data(), received);
    }
    return output;
}

Json run_orca(const Arguments& arguments, std::string input) {
    Handle input_read;
    Handle input_write;
    Handle output_read;
    Handle output_write;
    create_pipes(input_read, input_write, output_read, output_write);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input_read.get();
    startup.hStdOutput = output_write.get();
    startup.hStdError = output_write.get();
    PROCESS_INFORMATION process_info{};
    const std::wstring executable = resolve_executable();
    std::wstring command_line = make_command_line(executable, arguments);
    if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr, nullptr,
                        TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                        &process_info)) {
        throw std::runtime_error("start Orca computer-use command");
    }
    Handle process(process_info.hProcess);
    Handle thread(process_info.hThread);
    input_read = Handle{};
    output_write = Handle{};
    const HANDLE writer_pipe = input_write.release();
    std::thread writer(write_stdin, writer_pipe, std::move(input));
    std::string output;
    try {
        output = read_process_output(process.get(), output_read.get());
    } catch (...) {
        TerminateProcess(process.get(), 1U);
        WaitForSingleObject(process.get(), 5000U);
        writer.join();
        throw;
    }
    writer.join();
    DWORD exit_code = 0U;
    if (!GetExitCodeProcess(process.get(), &exit_code) || exit_code != 0U) {
        throw std::runtime_error("Orca computer-use command failed");
    }
    try {
        const Json response = Json::parse(output);
        if (!response.is_object() || !response.value("ok", false)) {
            throw std::runtime_error("Orca did not confirm the requested operation");
        }
        return response;
    } catch (const Json::exception&) {
        throw std::runtime_error("Orca returned invalid JSON");
    }
}

std::pair<Arguments, std::string> build_command(std::string_view operation,
                                                const Json& arguments) {
    std::string input;
    if (operation == "list-apps" || operation == "list-windows" ||
        operation == "get-app-state" || operation == "restore-window") {
        return {build_read_command(operation, arguments), std::move(input)};
    }
    if (operation == "click") {
        return {build_click_command(arguments), std::move(input)};
    }
    if (operation == "perform-secondary-action" || operation == "set-value") {
        return {build_element_command(operation, arguments, input),
                std::move(input)};
    }
    if (operation == "type-text" || operation == "paste-text") {
        return {build_text_command(operation, arguments, input), std::move(input)};
    }
    if (operation == "press-key" || operation == "hotkey") {
        return {build_key_command(operation, arguments), std::move(input)};
    }
    if (operation == "scroll") {
        return {build_scroll_command(arguments), std::move(input)};
    }
    if (operation == "drag") {
        return {build_drag_command(arguments), std::move(input)};
    }
    throw std::invalid_argument("unsupported computer operation");
}

} // namespace

nlohmann::json OrcaComputerProvider::invoke(const nlohmann::json& request) const {
    if (!request.is_object() || request.size() != 2U ||
        !request.contains("operation") || !request["operation"].is_string() ||
        !request.contains("arguments") || !request["arguments"].is_object()) {
        throw std::invalid_argument("computer request must contain operation and arguments");
    }
    const auto [command, input] = build_command(
        request["operation"].get<std::string>(), request["arguments"]);
    return run_orca(command, input);
}

} // namespace hermes
