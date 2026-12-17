// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/RemoteAccess/Keys.hpp"

#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <utility>

namespace kaarne::RemoteAccess
{
    namespace
    {
        [[nodiscard]] bool is_base64_char(char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/';
        }

        [[nodiscard]] std::string_view trim(std::string_view text)
        {
            const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
            while (!text.empty() && blank(text.front()))
            {
                text.remove_prefix(1);
            }
            while (!text.empty() && blank(text.back()))
            {
                text.remove_suffix(1);
            }
            return text;
        }

        // Wipes the string it guards on every exit path.
        struct WipeOnExit
        {
            std::string& text;
            ~WipeOnExit() { secure_wipe(text); }
        };

        [[nodiscard]] std::string step_failure(std::string_view step, const RunResult& result, std::chrono::milliseconds timeout)
        {
            if (!result.started)
            {
                return std::string(step) + " could not start: " + result.error;
            }
            if (result.timed_out)
            {
                return std::string(step) + " did not exit within " + std::to_string(timeout.count()) + " ms; killed";
            }
            return std::string(step) + " exited " + std::to_string(result.exit_code);
        }
    } // namespace

    bool valid_key_text(std::string_view text)
    {
        if (text.size() != kKeyTextLength || text.back() != '=')
        {
            return false;
        }
        return std::all_of(text.begin(), text.end() - 1, is_base64_char);
    }

    void secure_wipe(char* data, std::size_t size) noexcept
    {
        volatile char* p = data;
        for (std::size_t i = 0; i < size; ++i)
        {
            p[i] = 0;
        }
    }

    void secure_wipe(std::string& text) noexcept
    {
        // capacity(), not size(): a shrunk string may still hold earlier bytes past its end.
        if (text.capacity() > 0)
        {
            secure_wipe(text.data(), text.capacity());
        }
        text.clear();
    }

    SecretKey::~SecretKey()
    {
        wipe();
    }

    SecretKey::SecretKey(SecretKey&& other) noexcept : bytes_(other.bytes_), set_(other.set_)
    {
        other.wipe();
    }

    SecretKey& SecretKey::operator=(SecretKey&& other) noexcept
    {
        if (this != &other)
        {
            wipe();
            bytes_ = other.bytes_;
            set_ = other.set_;
            other.wipe();
        }
        return *this;
    }

    std::optional<SecretKey> SecretKey::from_text(std::string_view text)
    {
        text = trim(text);
        if (!valid_key_text(text))
        {
            return std::nullopt;
        }
        SecretKey key;
        std::copy(text.begin(), text.end(), key.bytes_.begin());
        key.set_ = true;
        return key;
    }

    std::string_view SecretKey::view() const
    {
        return set_ ? std::string_view(bytes_.data(), bytes_.size()) : std::string_view();
    }

    void SecretKey::wipe() noexcept
    {
        secure_wipe(bytes_.data(), bytes_.size());
        set_ = false;
    }

    bool SecretKey::all_zero() const
    {
        return std::all_of(bytes_.begin(), bytes_.end(), [](char c) { return c == 0; });
    }

    RunResult run_process_with_input(
        const std::filesystem::path& program, const std::vector<std::string>& args, std::string_view input, std::chrono::milliseconds timeout)
    {
        RunResult result;
        Platform::CommandSpec command;
        command.program = Platform::CommandArg(kaarne::utf8_string(program));
        for (const auto& arg : args)
        {
            command.args.emplace_back(arg);
        }
        command.separate_stderr = true; // stdout carries the key text and nothing else
        auto process = Orchestrator::AgentProcess::spawn(command, "remote-access-keys");
        if (!process)
        {
            result.error = process.error().message;
            return result;
        }
        result.started = true;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        if (!input.empty())
        {
            std::string frame(input);
            WipeOnExit wipe_frame{frame};
            if (auto written = (*process)->write_input(frame, deadline); !written)
            {
                (*process)->kill();
                result.error = "writing stdin failed";
                return result;
            }
        }
        (void)(*process)->close_input();
        const auto bound_ms = static_cast<int>(std::max<std::chrono::milliseconds::rep>(1, timeout.count()));
        const std::optional<int> exit_code = (*process)->wait(bound_ms);
        if (!exit_code)
        {
            (*process)->kill();
            result.timed_out = true;
            return result;
        }
        result.exit_code = *exit_code;
        result.output = (*process)->read_output();
        std::string stderr_text = (*process)->read_error();
        secure_wipe(stderr_text);
        return result;
    }

    std::expected<KeyPair, std::string> generate_key_pair(const std::filesystem::path& wg, const RunInputFn& run, std::chrono::milliseconds timeout)
    {
        if (!run)
        {
            return std::unexpected(std::string("no process runner configured"));
        }
        RunResult generated = run(wg, {"genkey"}, std::string_view(), timeout);
        WipeOnExit wipe_generated{generated.output};
        if (!generated.started || generated.timed_out || generated.exit_code != 0)
        {
            return std::unexpected(step_failure("wg genkey", generated, timeout));
        }
        std::optional<SecretKey> private_key = SecretKey::from_text(generated.output);
        if (!private_key)
        {
            return std::unexpected(std::string("wg genkey printed something that is not a WireGuard key"));
        }

        // The private key goes to `wg pubkey` on stdin with its trailing newline, exactly as `wg genkey | wg pubkey`.
        std::string input(private_key->view());
        input.push_back('\n');
        WipeOnExit wipe_input{input};
        RunResult derived = run(wg, {"pubkey"}, input, timeout);
        WipeOnExit wipe_derived{derived.output};
        if (!derived.started || derived.timed_out || derived.exit_code != 0)
        {
            return std::unexpected(step_failure("wg pubkey", derived, timeout));
        }
        const std::string_view public_text = trim(derived.output);
        if (!valid_key_text(public_text))
        {
            return std::unexpected(std::string("wg pubkey printed something that is not a WireGuard key"));
        }
        if (public_text == private_key->view())
        {
            return std::unexpected(std::string("wg pubkey echoed its input; refusing a public key equal to the private key"));
        }
        KeyPair pair;
        pair.private_key = std::move(*private_key);
        pair.public_key = std::string(public_text);
        return pair;
    }
} // namespace kaarne::RemoteAccess
