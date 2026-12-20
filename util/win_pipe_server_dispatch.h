#pragma once

#include "win_pipe.h"

#include <cstddef>
#include <cstring>
#include <exception>
#include <list>
#include <string_view>

#ifdef GBWINDOWS
namespace gb::yadro::util
{
    struct pipe_admission_options
    {
        std::size_t data_slots = 240;
        std::size_t provisional_slots = 14;
        std::chrono::milliseconds queue_timeout{ pipe_io_timeout_ms };
        std::chrono::milliseconds client_write_timeout{ pipe_io_timeout_ms };
        std::chrono::milliseconds client_reply_timeout{ pipe_io_timeout_ms };
    };

    // Only transport control is marked here. A data route can never acquire a control worker
    // based on request contents beyond selecting a name registered with this type.
    template<class Fn>
    struct pipe_control_handler
    {
        Fn fn;
    };

    template<class Fn>
    pipe_control_handler(Fn) -> pipe_control_handler<Fn>;

    template<named_server_function_tuple_c Route>
    [[nodiscard]] auto pipe_control_route(Route route)
    {
        return std::tuple{ std::get<0>(route),
            pipe_control_handler{ std::move(std::get<1>(route)) } };
    }

    namespace pipe_dispatch_detail
    {
        using clock = std::chrono::steady_clock;
        using deadline = clock::time_point;
        using namespace std::chrono_literals;

        struct refused {};

        template<class T>
        [[nodiscard]] std::vector<char> serialize_reply(const T& value)
        {
            archive::omem_archive<> output;
            output(value);
            return output.get_stream().buffer();
        }

        [[nodiscard]] inline auto error_reply(std::string message)
        {
            return serialize_reply(std::expected<void, std::string>{ std::unexpected{ std::move(message) } });
        }

        struct route
        {
            std::string name;
            bool control{};
            bool shutdown{};
            using invoke_t = std::function<std::vector<char>(
                std::vector<char>, winpipe_server_state&, const std::function<void()>&)>;
            invoke_t invoke;
        };

        template<class>
        inline constexpr bool is_control_handler = false;
        template<class Fn>
        inline constexpr bool is_control_handler<pipe_control_handler<Fn>> = true;

        template<class Fn>
        [[nodiscard]] auto make_invoke(Fn fn)
        {
            return [fn = std::move(fn)](std::vector<char> frame,
                winpipe_server_state&, const std::function<void()>& commit) mutable
                {
                    archive::imem_archive<> input{ std::move(frame) };
                    callable_pure_args_t<Fn> arguments{};
                    input(arguments);
                    commit();
                    using result_t = callable_return_t<Fn>;
                    using reply_t = std::expected<result_t, std::string>;
                    if constexpr (std::is_void_v<result_t>)
                    {
                        std::apply(fn, std::move(arguments));
                        return serialize_reply(reply_t{});
                    }
                    else
                        return serialize_reply(reply_t{ std::apply(fn, std::move(arguments)) });
                };
        }

        template<named_server_function_tuple_c Route>
        [[nodiscard]] route make_route(Route value)
        {
            auto [name, fn] = std::move(value);
            using fn_t = decltype(fn);
            if constexpr (std::same_as<fn_t, acknowledged_pipe_shutdown>)
            {
                return { name, true, true,
                    [fn = std::move(fn)](std::vector<char>, winpipe_server_state& state,
                        const std::function<void()>& commit)
                        {
                            commit();
                            auto ack = pipe_shutdown_refused;
                            if (!fn.allow || fn.allow())
                                ack = state.latch_shutdown() ? pipe_shutdown_accepted : pipe_shutdown_already_started;
                            return serialize_reply(std::expected<std::uint8_t, std::string>{ ack });
                        } };
            }
            else if constexpr (is_control_handler<fn_t>)
            {
                static_assert(std::tuple_size_v<callable_pure_args_t<decltype(fn.fn)>> == 0,
                    "control routes accept no arguments");
                return { name, true, false, make_invoke(std::move(fn.fn)) };
            }
            else
                return { name, false, false, make_invoke(std::move(fn)) };
        }

        // A worker exclusively owns the handle until it publishes completion. The tagged
        // OVERLAPPED event keeps this local I/O out of the classifier's completion port.
        class worker_pipe
        {
        public:
            explicit worker_pipe(HANDLE pipe) : pipe_{ pipe } {}

            [[nodiscard]] std::vector<char> arguments(deadline due, HANDLE shutdown)
            {
                std::uint64_t size{};
                transfer<false>(reinterpret_cast<char*>(&size), sizeof(size), due, shutdown);
                validate_pipe_frame_size(size);
                std::vector<char> frame(static_cast<std::size_t>(size));
                transfer<false>(frame.data(), frame.size(), due, shutdown);
                return frame;
            }

            void reply(const std::vector<char>& frame, deadline due)
            {
                const auto size = static_cast<std::uint64_t>(frame.size());
                transfer<true>(reinterpret_cast<const char*>(&size), sizeof(size), due, nullptr);
                transfer<true>(frame.data(), frame.size(), due, nullptr);
            }

            [[nodiscard]] const char* departure() noexcept
            {
                // The worker owns the connected handle. Use the native FSCTL entry so
                // NPFS receives a file-system control request, with no IOCP context.
                constexpr ULONG fsctl_pipe_peek = 0x0011400C;
                constexpr ULONG status_pending = 0x00000103;
                constexpr ULONG status_buffer_overflow = 0x80000005;
                constexpr ULONG status_pipe_disconnected = 0xC00000B0;
                constexpr ULONG status_pipe_closing = 0xC00000B1;
                constexpr ULONG status_pipe_broken = 0xC000014B;
                constexpr ULONG connected = 3;

                // Native IO_STATUS_BLOCK layout, without bringing in the WDK headers.
                struct native_io_status
                {
                    union { LONG status; PVOID pointer; };
                    ULONG_PTR information;
                } io{};
                static_assert(offsetof(native_io_status, information) == sizeof(void*));
                using apc_routine = void (NTAPI*)(PVOID, native_io_status*, ULONG);
                using fs_control = LONG (NTAPI*)(HANDLE, HANDLE, apc_routine, PVOID,
                    native_io_status*, ULONG, PVOID, ULONG, PVOID, ULONG);
                struct native_entry
                {
                    fs_control call{};
                    DWORD error{};
                };
                static const auto entry = []() noexcept -> native_entry
                    {
                        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
                        if (!ntdll)
                            return { nullptr, GetLastError() };
                        const auto address = GetProcAddress(ntdll, "NtFsControlFile");
                        if (!address)
                            return { nullptr, GetLastError() };
                        return { reinterpret_cast<fs_control>(address), ERROR_SUCCESS };
                    }();
                const auto indeterminate = [](const char* operation, const char* kind, ULONG code) noexcept -> const char*
                    {
                        try
                        {
                            thread_local std::string reason;
                            reason = std::format("indeterminate peer state ({} {} 0x{:08X})",
                                operation, kind, code);
                            return reason.c_str();
                        }
                        catch (...)
                        {
                            return "indeterminate peer state (diagnostic unavailable)";
                        }
                    };

                if (!entry.call)
                    return indeterminate("resolve NtFsControlFile", "Win32", entry.error);
                unique_win_handle completion{ CreateEventW(nullptr, TRUE, FALSE, nullptr) };
                if (!completion.valid())
                    return indeterminate("create peek event", "Win32", GetLastError());

                struct peek_result
                {
                    ULONG state{};
                    ULONG available{};
                    ULONG messages{};
                    ULONG message_bytes{};
                    std::array<char, sizeof(std::uint64_t) + sizeof(std::uint32_t)> prefix{};
                } result;
                static_assert(sizeof(result) == 28);
                auto status = static_cast<ULONG>(entry.call(pipe_, completion.get(), nullptr,
                    nullptr, &io, fsctl_pipe_peek, nullptr, 0, &result, sizeof(result)));
                if (status == status_pending)
                {
                    const auto observed = WaitForSingleObject(completion.get(), 0);
                    if (observed != WAIT_OBJECT_0)
                    {
                        const auto wait_error = observed == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
                        // No other work is pending on this worker-owned handle. Refuse an
                        // unresolved peek, but retain its buffer and status block through drain.
                        CancelIoEx(pipe_, nullptr);
                        if (WaitForSingleObject(completion.get(), INFINITE) != WAIT_OBJECT_0)
                            std::terminate();
                        if (observed == WAIT_FAILED)
                            return indeterminate("wait for peek", "Win32", wait_error);
                        return indeterminate("pending peek", "NTSTATUS", static_cast<ULONG>(io.status));
                    }
                    status = static_cast<ULONG>(io.status);
                }

                if (status == status_pipe_disconnected || status == status_pipe_closing || status == status_pipe_broken)
                    return "closed peer";
                if (status != 0 && status != status_buffer_overflow)
                    return indeterminate("FSCTL_PIPE_PEEK", "NTSTATUS", status);
                if (io.information < offsetof(peek_result, prefix) || io.information > sizeof(result))
                    return indeterminate("FSCTL_PIPE_PEEK returned an invalid header length", "NTSTATUS", status);
                if (result.state != connected)
                    return "closed peer";
                if (!result.available)
                    return nullptr;
                if (io.information == sizeof(result) && result.available == result.prefix.size())
                {
                    std::uint64_t frame_bytes{};
                    std::uint32_t id{};
                    std::memcpy(&frame_bytes, result.prefix.data(), sizeof(frame_bytes));
                    std::memcpy(&id, result.prefix.data() + sizeof(frame_bytes), sizeof(id));
                    if (frame_bytes == sizeof(id) && id == server_disconnect)
                        return "framed disconnect";
                }
                return "unexpected bytes after arguments";
            }

        private:
            bool prepare(OVERLAPPED& io) const noexcept
            {
                io.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(event_.get()) | 1u);
                return ResetEvent(event_.get()) != FALSE;
            }

            void retire(OVERLAPPED& io) const noexcept
            {
                CancelIoEx(pipe_, &io);
                DWORD ignored{};
                static_cast<void>(GetOverlappedResult(pipe_, &io, &ignored, TRUE));
            }

            template<bool Write, class Byte>
            void transfer(Byte* data, std::size_t count, deadline due, HANDLE shutdown)
            {
                while (count != 0)
                {
                    if (clock::now() >= due || (shutdown && WaitForSingleObject(shutdown, 0) == WAIT_OBJECT_0))
                        throw refused{};
                    OVERLAPPED io{};
                    if (!prepare(io))
                        throw refused{};
                    const auto chunk = static_cast<DWORD>((std::min)(count, static_cast<std::size_t>(pipe_chunk_size)));
                    const auto complete = [&]
                        {
                            if constexpr (Write)
                                return WriteFile(pipe_, data, chunk, nullptr, &io);
                            else
                                return ReadFile(pipe_, data, chunk, nullptr, &io);
                        }();
                    if (!complete)
                    {
                        if (GetLastError() != ERROR_IO_PENDING)
                            throw refused{};
                        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(due - clock::now());
                        const HANDLE events[]{ event_.get(), shutdown };
                        if (WaitForMultipleObjects(shutdown ? 2u : 1u, events, FALSE,
                            static_cast<DWORD>((std::max)(0ms, remaining).count())) != WAIT_OBJECT_0)
                        {
                            retire(io);
                            throw refused{};
                        }
                    }
                    DWORD bytes{};
                    if (!GetOverlappedResult(pipe_, &io, &bytes, FALSE))
                    {
                        if (GetLastError() == ERROR_IO_INCOMPLETE)
                            retire(io);
                        throw refused{};
                    }
                    if (bytes == 0 || clock::now() >= due)
                        throw refused{};
                    data += bytes;
                    count -= bytes;
                }
            }

            HANDLE pipe_;
            unique_win_handle event_{ create_pipe_event() };
        };

        enum class phase { first_byte, call_frame, name_length, name_frame, control_args,
                           promote, queued_data, queued_control, running, retiring };
        enum class slot_kind { provisional, data };

        struct peer
        {
            peer(unique_win_handle pipe, std::uint64_t serial, deadline accepted)
                : pipe{ std::move(pipe) }, serial{ serial }, classification_due{ accepted } {}

            unique_win_handle pipe;
            const std::uint64_t serial;
            slot_kind slot = slot_kind::provisional;
            bool established{};
            bool evicting{};
            bool pending{};
            bool control{};
            phase state = phase::first_byte;
            deadline classification_due;
            deadline idle_since{};
            deadline queue_due{};
            deadline assembly_due{};
            deadline finished_at{};
            std::uint64_t queue_serial{};
            const route* target{};
            OVERLAPPED io{};
            std::array<char, 256> bytes{};
            DWORD filled{};
            DWORD required{};
            std::atomic_bool finished{};
            bool responded{}; // Written by the worker before it publishes finished.
        };

        class dispatcher
        {
        public:
            using submit_t = std::function<void(std::function<void()>)>;

            dispatcher(const pipe_admission_options& limits, pipe_server_timeouts timeouts,
                std::size_t data_workers, std::vector<route> routes, submit_t submit,
                std::shared_ptr<logger> log)
                : limits_{ limits }, io_budget_{ timeouts.io_ms }, workers_{ data_workers },
                  routes_{ std::move(routes) }, submit_{ std::move(submit) }, log_{ std::move(log) }
            {
                if (!port_.valid())
                    throw util::exception_t("failed to open pipe completion port: ", GetLastError());
                if (workers_ == 0 || limits_.data_slots == 0 || limits_.provisional_slots == 0
                    || limits_.data_slots > 240 || limits_.provisional_slots > 14
                    || limits_.client_reply_timeout <= 0ms || limits_.client_write_timeout <= 0ms
                    || limits_.queue_timeout < (std::max)(limits_.client_reply_timeout, limits_.client_write_timeout))
                    throw util::exception_t("invalid pipe admission limits");
                if (pipe_timeout_milliseconds(limits_.queue_timeout) == INFINITE)
                    throw util::exception_t("invalid pipe queue timeout");
            }

            void run(pipe_listener_t& listener)
            {
                std::jthread classifier([this] { classify(); });
                std::exception_ptr accept_error;
                try
                {
                    while (!state_.shutdown)
                    {
                        auto pipe = listener.accept(state_.shutdown_event.get());
                        if (!pipe)
                            break;
                        const auto accepted = clock::now();
                        if (!handoff(listener, *pipe, accepted) && !state_.shutdown)
                            listener.reuse_refused_instance(std::move(*pipe));
                    }
                }
                catch (...)
                {
                    accept_error = std::current_exception();
                }

                listener.close();
                state_.request_shutdown();
                listener_done_ = true;
                wake();
                classifier.join();
                if (accept_error)
                    std::rethrow_exception(accept_error);
                if (classification_error_)
                    std::rethrow_exception(classification_error_);
            }

        private:
            [[nodiscard]] std::size_t capacity() const noexcept
            {
                return limits_.data_slots + limits_.provisional_slots;
            }

            void wake() const noexcept { PostQueuedCompletionStatus(port_.get(), 0, 0, nullptr); }

            template<class... Args>
            void trace(const peer& connection, Args&&... args) const noexcept
            {
                try
                {
                    if (log_)
                        log_->writeln(time_stamp(), ':', connection.pipe.get(), ':', std::forward<Args>(args)...);
                }
                catch (...)
                {}
            }

            bool handoff(pipe_listener_t& listener, unique_win_handle& pipe, deadline accepted)
            {
                std::unique_lock lock{ incoming_mutex_ };
                if (accepted_ == capacity())
                {
                    want_slot_ = true;
                    wake();
                    while (want_slot_ && !state_.shutdown)
                        incoming_changed_.wait_for(lock, 20ms);
                }
                if (state_.shutdown || accepted_ == capacity())
                    return false;
                // Publish the replacement while this instance is still owned. A fast
                // disconnect on the classifier cannot make the pipe name lapse.
                listener.prepare();
                incoming_.emplace_back(std::move(pipe), ++serial_, accepted + io_budget_);
                ++accepted_;
                wake();
                return true;
            }

            void take_incoming()
            {
                std::list<peer> incoming;
                std::size_t accepted{};
                {
                    std::lock_guard lock{ incoming_mutex_ };
                    incoming.splice(incoming.end(), incoming_);
                    accepted = accepted_;
                }
                while (!incoming.empty())
                {
                    peers_.splice(peers_.end(), incoming, incoming.begin());
                    auto& connection = peers_.back();
                    if (provisionals_ != limits_.provisional_slots)
                        ++provisionals_;
                    else
                    {
                        connection.slot = slot_kind::data;
                        ++data_slots_;
                    }
                    trace(connection, "accepted connection ", connection.serial,
                        "; accepted ", accepted, "; data slots ", data_slots_,
                        "; provisional slots ", provisionals_);
                    if (state_.shutdown || !CreateIoCompletionPort(connection.pipe.get(), port_.get(),
                        reinterpret_cast<ULONG_PTR>(&connection), 0))
                    {
                        retire(connection, "listener stopped or I/O registration failed");
                        continue;
                    }
                    begin_read(connection, phase::first_byte, 1);
                }
            }

            void begin_read(peer& connection, phase next, std::size_t size)
            {
                connection.state = next;
                connection.filled = 0;
                connection.required = static_cast<DWORD>(size);
                post_read(connection);
            }

            void post_read(peer& connection)
            {
                connection.io = {};
                connection.pending = ReadFile(connection.pipe.get(), connection.bytes.data() + connection.filled,
                    connection.required - connection.filled, nullptr, &connection.io)
                    || GetLastError() == ERROR_IO_PENDING;
                if (!connection.pending)
                    retire(connection, "closed peer or classification read failed");
            }

            template<class T>
            [[nodiscard]] static T read_scalar(const char* bytes) noexcept
            {
                T value{};
                std::memcpy(&value, bytes, sizeof(value));
                return value;
            }

            void on_read(peer& connection, DWORD transferred, bool success)
            {
                connection.pending = false;
                if (connection.state == phase::retiring)
                {
                    if (!connection.evicting || !success || !transferred || state_.shutdown)
                        return;
                    // The read completed before cancellation. Its first byte owns the connection.
                    connection.evicting = false;
                    connection.state = phase::first_byte;
                    trace(connection, "first byte won idle eviction race; connection ", connection.serial);
                }
                if (!success || !transferred || state_.shutdown
                    || (connection.classification_due != deadline::max() && clock::now() >= connection.classification_due))
                {
                    retire(connection, "classification read closed, expired or cancelled");
                    return;
                }
                connection.filled += transferred;
                if (connection.filled != connection.required)
                {
                    post_read(connection);
                    return;
                }

                switch (connection.state)
                {
                case phase::first_byte:
                    connection.classification_due = clock::now() + io_budget_;
                    connection.state = phase::call_frame;
                    connection.required = sizeof(std::uint64_t) + sizeof(std::uint32_t);
                    post_read(connection); // Keep the first byte already read.
                    break;
                case phase::call_frame:
                    read_call(connection);
                    break;
                case phase::name_length:
                {
                    const auto size = read_scalar<std::uint64_t>(connection.bytes.data());
                    // Bound the outer payload plus its eight-byte length prefix. The
                    // archive string's inner count is verified too, before constructing it.
                    if (size <= sizeof(std::uint64_t) || size > connection.bytes.size() - sizeof(size))
                        retire(connection, "invalid or overlong function name frame");
                    else
                        begin_read(connection, phase::name_frame, static_cast<std::size_t>(size));
                    break;
                }
                case phase::name_frame:
                    classify_name(connection);
                    break;
                case phase::control_args:
                    if (read_scalar<std::uint64_t>(connection.bytes.data()) != 0)
                        retire(connection, "control must have an empty argument frame");
                    else
                    {
                        connection.queue_due = clock::now() + limits_.queue_timeout;
                        connection.state = phase::queued_control;
                    }
                    break;
                default:
                    retire(connection, "unexpected classification state");
                    break;
                }
            }

            void read_call(peer& connection)
            {
                const auto size = read_scalar<std::uint64_t>(connection.bytes.data());
                const auto id = read_scalar<std::uint32_t>(connection.bytes.data() + sizeof(size));
                if (size != sizeof(id))
                    retire(connection, "call ID frame must contain exactly four bytes");
                else if (id == server_disconnect)
                    retire(connection, "disconnect");
                else if (id == server_shutdown)
                {
                    trace(connection, "client requested shutdown");
                    state_.request_shutdown();
                    retire(connection, "legacy stop");
                }
                else if (id == 0)
                    begin_read(connection, phase::name_length, sizeof(std::uint64_t));
                else
                    retire(connection, "invalid named call ID");
            }

            void classify_name(peer& connection)
            {
                const auto count = read_scalar<std::uint64_t>(connection.bytes.data());
                if (count != connection.required - sizeof(count))
                {
                    retire(connection, "invalid inner function name size");
                    return;
                }
                const std::string_view name{ connection.bytes.data() + sizeof(count), static_cast<std::size_t>(count) };
                const auto target = std::ranges::find_if(routes_, [&](const route& candidate) { return candidate.name == name; });
                if (target == routes_.end())
                {
                    // A refusal is a closed pipe. Unknown names do not use the control executor.
                    retire(connection, "unregistered function");
                    return;
                }
                connection.target = &*target;
                connection.control = target->control;
                trace(connection, "client requested function: ", target->name);
                if (target->control)
                    begin_read(connection, phase::control_args, sizeof(std::uint64_t));
                else if (connection.slot == slot_kind::data)
                    enqueue_data(connection);
                else
                    connection.state = phase::promote;
            }

            void enqueue_data(peer& connection)
            {
                connection.state = phase::queued_data;
                connection.queue_due = clock::now() + limits_.queue_timeout;
                connection.queue_serial = ++queue_serial_;
                trace(connection, "queued data connection ", connection.serial);
            }

            void retire(peer& connection, const char* why) noexcept
            {
                connection.state = phase::retiring;
                connection.evicting = false;
                if (connection.pending)
                    CancelIoEx(connection.pipe.get(), &connection.io);
                trace(connection, "retiring connection ", connection.serial, ": ", why);
            }

            enum class eviction { pending, busy };
            eviction evict_idle()
            {
                auto eligible = [](const peer& value)
                    {
                        return value.established && value.slot == slot_kind::data
                            && value.state == phase::first_byte && value.pending
                            && !HasOverlappedIoCompleted(&value.io);
                    };
                if (std::ranges::any_of(peers_, &peer::evicting))
                    return eviction::pending;
                peer* oldest{};
                for (auto& value : peers_)
                    if (eligible(value) && (!oldest
                        || std::tie(value.idle_since, value.serial) < std::tie(oldest->idle_since, oldest->serial)))
                        oldest = &value;
                if (!oldest || !CancelIoEx(oldest->pipe.get(), &oldest->io))
                    return eviction::busy;
                oldest->evicting = true;
                oldest->state = phase::retiring;
                trace(*oldest, "evicting idle connection ", oldest->serial, "; idle ms ",
                    std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - oldest->idle_since).count());
                return eviction::pending;
            }

            void promote_or_refuse()
            {
                for (auto& connection : peers_)
                {
                    if (connection.state != phase::promote)
                        continue;
                    if (data_slots_ == limits_.data_slots)
                    {
                        if (evict_idle() == eviction::busy)
                            retire(connection, "all data slots claimed or busy");
                        continue;
                    }
                    connection.slot = slot_kind::data;
                    --provisionals_;
                    ++data_slots_;
                    enqueue_data(connection);
                }

                // The accept thread may have filled the reserved listener instance while all
                // established slots were occupied. Resolve that handoff only after retirement.
                std::lock_guard lock{ incoming_mutex_ };
                if (want_slot_ && (accepted_ < capacity() || evict_idle() == eviction::busy))
                {
                    want_slot_ = false;
                    incoming_changed_.notify_one();
                }
            }

            void remove_retired()
            {
                std::size_t removed{};
                for (auto it = peers_.begin(); it != peers_.end();)
                {
                    if (it->state != phase::retiring || it->pending)
                    {
                        ++it;
                        continue;
                    }
                    if (it->slot == slot_kind::data)
                        --data_slots_;
                    else
                        --provisionals_;
                    it = peers_.erase(it);
                    ++removed;
                }
                if (removed)
                {
                    std::lock_guard lock{ incoming_mutex_ };
                    accepted_ -= removed;
                    incoming_changed_.notify_one();
                }
            }

            void refresh()
            {
                const auto now = clock::now();
                const bool stopped = state_.shutdown;
                for (auto& connection : peers_)
                {
                    if (connection.state == phase::running)
                    {
                        if (!connection.finished.load(std::memory_order_acquire))
                            continue;
                        if (connection.control)
                            --control_running_;
                        else
                            --data_running_;
                        if (!connection.responded || stopped)
                        {
                            retire(connection, "dispatched request finished");
                            continue;
                        }
                        connection.established |= !connection.control;
                        connection.idle_since = connection.finished_at;
                        connection.classification_due = connection.established ? deadline::max() : now + io_budget_;
                        connection.finished = false;
                        begin_read(connection, phase::first_byte, 1);
                    }
                    else if (connection.state == phase::queued_data || connection.state == phase::queued_control)
                    {
                        const bool recognized_stop = connection.state == phase::queued_control && connection.target->shutdown;
                        if (now >= connection.queue_due || (stopped && !recognized_stop))
                            retire(connection, stopped ? "shutdown before request dispatch" : "request queue expired");
                    }
                    else if (connection.state != phase::retiring && (now >= connection.classification_due || stopped))
                        retire(connection, stopped ? "shutdown before request recognition" : "classification expired");
                }
                remove_retired();
            }

            void schedule()
            {
                if (!state_.shutdown)
                    promote_or_refuse();

                if (!control_running_)
                    for (auto& connection : peers_)
                        if (connection.state == phase::queued_control)
                        {
                            assign(connection, true);
                            break;
                        }
                while (data_running_ < workers_ && !state_.shutdown)
                {
                    peer* next{};
                    for (auto& candidate : peers_)
                        if (candidate.state == phase::queued_data && (!next || candidate.queue_serial < next->queue_serial))
                            next = &candidate;
                    if (!next)
                        break;
                    if (clock::now() >= next->queue_due)
                        retire(*next, "data queue expired before assignment");
                    else
                        assign(*next, false);
                }
            }

            void assign(peer& connection, bool control)
            {
                auto& active = control ? control_running_ : data_running_;
                ++active;
                connection.state = phase::running;
                connection.assembly_due = clock::now() + io_budget_;
                const auto task = [this, &connection] { execute(connection); };
                try
                {
                    if (control)
                        static_cast<void>(control_pool_(task));
                    else
                        submit_(task);
                }
                catch (...)
                {
                    --active;
                    retire(connection, "executor submission failed");
                }
            }

            void execute(peer& connection) noexcept
            {
                connection.responded = false;
                try
                {
                    worker_pipe io{ connection.pipe.get() };
                    auto args = connection.control ? std::vector<char>{}
                        : io.arguments(connection.assembly_due, state_.shutdown_event.get());
                    trace(connection, "received parameters for function: ", connection.target->name);
                    const auto commit = [&]
                        {
                            if (const auto reason = io.departure())
                            {
                                trace(connection, "refusing connection ", connection.serial, ": ", reason);
                                throw refused{};
                            }
                            std::lock_guard commit_lock{ state_.active_connections_mutex };
                            const auto now = clock::now();
                            if (now >= connection.assembly_due || now >= connection.queue_due
                                || (!connection.target->shutdown && state_.shutdown))
                                throw refused{};
                        };
                    std::vector<char> response;
                    try
                    {
                        response = connection.target->invoke(std::move(args), state_, commit);
                    }
                    catch (const refused&)
                    {
                        throw;
                    }
                    catch (const std::exception& error)
                    {
                        response = error_reply(error.what());
                    }
                    catch (...)
                    {
                        response = error_reply("unknown handler exception");
                    }
                    if (connection.target->shutdown)
                    {
                        trace(connection, "decoded shutdown acknowledgment: ",
                            response.empty() ? 0u : static_cast<unsigned>(static_cast<unsigned char>(response.back())));
                        wake(); // Do not wait for the acknowledgement write to begin listener drain.
                    }
                    io.reply(response, clock::now() + io_budget_);
                    trace(connection, "sent response from function: ", connection.target->name);
                    connection.responded = true;
                }
                catch (...)
                {
                    // Closing the pipe is an existing DLL reconnect signal. Closing the
                    // server handle also leaves already written reply bytes available.
                }
                connection.finished_at = clock::now();
                wake(); // The wait loop also polls, in case it wakes before publication.
                connection.finished.store(true, std::memory_order_release);
            }

            void classify() noexcept
            {
                for (;;)
                {
                    try
                    {
                        take_incoming();
                        refresh();
                        schedule();
                    }
                    catch (...)
                    {
                        if (!classification_error_)
                            classification_error_ = std::current_exception();
                        state_.request_shutdown();
                    }

                    if (listener_done_ && peers_.empty())
                    {
                        std::lock_guard lock{ incoming_mutex_ };
                        if (incoming_.empty())
                            break;
                    }
                    DWORD bytes{};
                    ULONG_PTR key{};
                    OVERLAPPED* io{};
                    const bool success = GetQueuedCompletionStatus(port_.get(), &bytes, &key, &io, 10) != FALSE;
                    if (io)
                        on_read(*reinterpret_cast<peer*>(key), bytes, success);
                }
                incoming_changed_.notify_all();
            }

            pipe_admission_options limits_;
            std::chrono::milliseconds io_budget_;
            std::size_t workers_;
            std::vector<route> routes_;
            submit_t submit_;
            std::shared_ptr<logger> log_;
            winpipe_server_state state_;
            unique_win_handle port_{ CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1) };
            gb::yadro::async::threadpool control_pool_{ 1 };
            std::list<peer> peers_;
            std::size_t data_slots_{};
            std::size_t provisionals_{};
            std::size_t data_running_{};
            std::size_t control_running_{};
            std::uint64_t queue_serial_{};

            std::mutex incoming_mutex_;
            std::condition_variable incoming_changed_;
            std::list<peer> incoming_;
            std::size_t accepted_{};
            std::uint64_t serial_{};
            bool want_slot_{};
            std::atomic_bool listener_done_{};
            std::exception_ptr classification_error_;
        };
    }

    // Opt-in server for named ta_explorer routes. The indexed server API remains available
    // through start_server, and the existing clients and serialized named requests are unchanged.
    template<class ThreadPool, named_server_function_tuple_c... Routes>
    void start_dispatched_pipe_server(ThreadPool& pool, const std::wstring& pipe,
        const pipe_server_options& options, const pipe_admission_options& limits,
        std::size_t data_workers, std::shared_ptr<logger> log, Routes... routes)
    {
        global_mutex name_mutex{ pipe_server_mutex_name(pipe) };
        std::unique_lock name{ name_mutex, std::defer_lock };
        if (!name.try_lock_for(std::chrono::milliseconds{ 100 }))
            throw util::exception_t("another pipe server already owns ", pipe_name_for_error(pipe));

        pipe_listener_t listener{ pipe, options, log };
        std::vector<pipe_dispatch_detail::route> catalog;
        catalog.reserve(sizeof...(routes));
        (catalog.push_back(pipe_dispatch_detail::make_route(std::move(routes))), ...);
        pipe_dispatch_detail::dispatcher dispatch{ limits, listener.timeouts(), data_workers,
            std::move(catalog), [&](std::function<void()> task) { static_cast<void>(pool(std::move(task))); },
            std::move(log) };
        dispatch.run(listener);
    }
}
#endif
