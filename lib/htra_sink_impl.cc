/* -*- c++ -*- */
/*
 * Copyright 2026 HAROGIC.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "htra_sink_impl.h"

#include <gnuradio/gr_complex.h>
#include <gnuradio/io_signature.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef HTRA_TX_WORKER_PATH
#define HTRA_TX_WORKER_PATH "/usr/local/bin/htra_tx_worker"
#endif

#ifndef HTRA_H2_LIBRARY_DIR
#define HTRA_H2_LIBRARY_DIR "/opt/h2api/lib/x86_64"
#endif

extern char** environ;

namespace gr {
namespace htra {

constexpr double htra_sink_impl::k_max_stream_sample_rate;
constexpr double htra_sink_impl::k_target_frame_seconds;
constexpr std::size_t htra_sink_impl::k_min_tx_points;
constexpr std::size_t htra_sink_impl::k_max_tx_points;
constexpr std::size_t htra_sink_impl::k_int16_per_iq;
constexpr std::size_t htra_sink_impl::k_buffer_count;
constexpr std::size_t htra_sink_impl::k_no_buffer;

namespace {

bool file_exists(const std::string& path)
{
    std::ifstream file(path);
    return file.good();
}

bool set_close_on_exec(int fd)
{
    const int current = ::fcntl(fd, F_GETFD);
    if (current < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFD, current | FD_CLOEXEC) == 0;
}

std::string directory_name(const std::string& path)
{
    const std::string::size_type slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return std::string(".");
    }
    if (slash == 0) {
        return std::string("/");
    }
    return path.substr(0, slash);
}

std::string normalize_token(std::string value)
{
    std::string result;
    result.reserve(value.size());

    for (unsigned char ch : value) {
        if (std::isspace(ch) || ch == '-') {
            if (!result.empty() && result.back() != '_') {
                result.push_back('_');
            }
        } else {
            result.push_back(static_cast<char>(std::tolower(ch)));
        }
    }

    while (!result.empty() && result.front() == '_') {
        result.erase(result.begin());
    }
    while (!result.empty() && result.back() == '_') {
        result.pop_back();
    }

    if (result == "complex_float32" || result == "complex32" || result == "complex") {
        return "fc32";
    }
    if (result == "complex_int16" || result == "complex16" || result == "cint16") {
        return "sc16";
    }
    if (result == "lowphasenoise") {
        return "low_phase_noise";
    }
    if (result == "lowspur") {
        return "low_spur";
    }
    if (result == "dbm" || result == "absolute_power_dbm") {
        return "power_dbm";
    }
    return result;
}

int validate_num_channels(int num_channels)
{
    if (num_channels < 1 || num_channels > 8) {
        throw std::invalid_argument("num_channels must be in range 1..8");
    }
    return num_channels;
}

std::size_t input_item_size(const std::string& input_type)
{
    const std::string normalized = normalize_token(input_type);
    if (normalized == "fc32") {
        return sizeof(gr_complex);
    }
    if (normalized == "sc16") {
        return sizeof(int16_t) * 2U;
    }
    throw std::invalid_argument("input_type must be 'fc32' or 'sc16'");
}

void require_token(const std::string& value,
                   const std::vector<std::string>& allowed,
                   const char* name)
{
    if (std::find(allowed.begin(), allowed.end(), value) == allowed.end()) {
        std::ostringstream message;
        message << name << " has unsupported value '" << value << "'";
        throw std::invalid_argument(message.str());
    }
}

std::string join_strings(const std::vector<std::string>& values, int count)
{
    std::ostringstream stream;
    for (int index = 0; index < count; ++index) {
        if (index != 0) {
            stream << ',';
        }
        stream << values[static_cast<std::size_t>(index)];
    }
    return stream.str();
}

std::string join_doubles(const std::vector<double>& values, int count)
{
    std::ostringstream stream;
    stream << std::setprecision(17);
    for (int index = 0; index < count; ++index) {
        if (index != 0) {
            stream << ',';
        }
        stream << values[static_cast<std::size_t>(index)];
    }
    return stream.str();
}

std::vector<std::string> build_worker_environment()
{
    std::vector<std::string> result;
    std::string old_ld_library_path;

    for (char** item = environ; item != nullptr && *item != nullptr; ++item) {
        const std::string entry(*item);
        const std::string prefix("LD_LIBRARY_PATH=");
        if (entry.compare(0, prefix.size(), prefix) == 0) {
            old_ld_library_path = entry.substr(prefix.size());
            continue;
        }
        result.push_back(entry);
    }

    std::string isolated_path = HTRA_H2_LIBRARY_DIR;
    if (!old_ld_library_path.empty()) {
        isolated_path += ":" + old_ld_library_path;
    }
    result.push_back("LD_LIBRARY_PATH=" + isolated_path);
    return result;
}

} // namespace

htra_sink::sptr htra_sink::make(
    const std::string& physical_interface,
    int device_number,
    const std::string& ip_address,
    const std::string& input_type,
    const std::string& gnss_antenna,
    const std::string& clock_source,
    double clock_frequency,
    const std::string& trigger_source,
    const std::string& trigger_action,
    const std::string& trigger_edge,
    bool trigger_out_enable,
    const std::string& trigger_out_action,
    const std::string& trigger_out_edge,
    int num_channels,
    double sample_rate,
    const std::string& lo_mode,
    const std::vector<double>& center_frequencies,
    const std::vector<double>& gain_values,
    const std::vector<std::string>& gain_types,
    const std::vector<std::string>& ports)
{
    return gnuradio::make_block_sptr<htra_sink_impl>(physical_interface,
                                                     device_number,
                                                     ip_address,
                                                     input_type,
                                                     gnss_antenna,
                                                     clock_source,
                                                     clock_frequency,
                                                     trigger_source,
                                                     trigger_action,
                                                     trigger_edge,
                                                     trigger_out_enable,
                                                     trigger_out_action,
                                                     trigger_out_edge,
                                                     0,
                                                     num_channels,
                                                     sample_rate,
                                                     lo_mode,
                                                     center_frequencies,
                                                     gain_values,
                                                     gain_types,
                                                     ports);
}

htra_sink::sptr htra_sink::make(int device_index,
                                int tx_channel_index,
                                double sample_rate,
                                double center_freq,
                                float level)
{
    return gnuradio::make_block_sptr<htra_sink_impl>("usb",
                                                     device_index,
                                                     "192.168.1.100",
                                                     "fc32",
                                                     "internal",
                                                     "internal",
                                                     100e6,
                                                     "bus",
                                                     "sweep",
                                                     "rising",
                                                     false,
                                                     "sweep",
                                                     "rising",
                                                     tx_channel_index,
                                                     1,
                                                     sample_rate,
                                                     "auto",
                                                     std::vector<double>{ center_freq },
                                                     std::vector<double>{ level },
                                                     std::vector<std::string>{ "power_dbm" },
                                                     std::vector<std::string>{ "tx" });
}

htra_sink_impl::htra_sink_impl(
    const std::string& physical_interface,
    int device_number,
    const std::string& ip_address,
    const std::string& input_type,
    const std::string& gnss_antenna,
    const std::string& clock_source,
    double clock_frequency,
    const std::string& trigger_source,
    const std::string& trigger_action,
    const std::string& trigger_edge,
    bool trigger_out_enable,
    const std::string& trigger_out_action,
    const std::string& trigger_out_edge,
    int first_channel_index,
    int num_channels,
    double sample_rate,
    const std::string& lo_mode,
    const std::vector<double>& center_frequencies,
    const std::vector<double>& gain_values,
    const std::vector<std::string>& gain_types,
    const std::vector<std::string>& ports)
    : gr::sync_block("htra_iq_sink",
                     gr::io_signature::make(validate_num_channels(num_channels),
                                            validate_num_channels(num_channels),
                                            input_item_size(input_type)),
                     gr::io_signature::make(0, 0, 0)),
      d_physical_interface(normalize_token(physical_interface)),
      d_device_number(device_number),
      d_ip_address(ip_address),
      d_input_type(normalize_token(input_type)),
      d_gnss_antenna(normalize_token(gnss_antenna)),
      d_clock_source(normalize_token(clock_source)),
      d_clock_frequency(clock_frequency),
      d_trigger_source(normalize_token(trigger_source)),
      d_trigger_action(normalize_token(trigger_action)),
      d_trigger_edge(normalize_token(trigger_edge)),
      d_trigger_out_enable(trigger_out_enable),
      d_trigger_out_action(normalize_token(trigger_out_action)),
      d_trigger_out_edge(normalize_token(trigger_out_edge)),
      d_first_channel_index(first_channel_index),
      d_num_channels(num_channels),
      d_sample_rate(sample_rate),
      d_tx_points(calculate_tx_points(sample_rate)),
      d_lo_mode(normalize_token(lo_mode)),
      d_center_frequencies(center_frequencies),
      d_gain_values(gain_values),
      d_gain_types(gain_types),
      d_ports(ports)
{
    require_token(d_physical_interface, { "usb", "eth" }, "physical_interface");
    require_token(d_input_type, { "fc32", "sc16" }, "input_type");
    require_token(d_gnss_antenna, { "internal", "external" }, "gnss_antenna");
    require_token(d_clock_source, { "internal", "external" }, "clock_source");
    require_token(d_trigger_source, { "bus", "external", "xpps" }, "trigger_source");
    require_token(d_trigger_action, { "sweep", "hop" }, "trigger_action");
    require_token(d_trigger_edge, { "rising", "falling" }, "trigger_edge");
    require_token(d_trigger_out_action,
                  { "sweep", "hop" },
                  "trigger_out_action");
    require_token(d_trigger_out_edge,
                  { "rising", "falling" },
                  "trigger_out_edge");
    require_token(d_lo_mode, { "auto", "low_phase_noise", "low_spur" }, "lo_mode");

    if (d_physical_interface == "usb" &&
        (d_device_number < 0 || d_device_number > 255)) {
        throw std::invalid_argument("device_number must be in range 0..255 for USB");
    }
    if (d_physical_interface == "eth" && d_ip_address.empty()) {
        throw std::invalid_argument("ip_address must not be empty for ETH");
    }
    if (d_first_channel_index < 0 || d_first_channel_index + d_num_channels > 8) {
        throw std::invalid_argument("selected channel range must fit in 0..7");
    }
    if (!std::isfinite(d_sample_rate) || d_sample_rate <= 0.0) {
        throw std::invalid_argument("sample_rate must be finite and > 0");
    }
    if (d_sample_rate > k_max_stream_sample_rate) {
        throw std::invalid_argument(
            "sample_rate exceeds the H2 stream-mode maximum of 62.5 MS/s");
    }

    if (!std::isfinite(d_clock_frequency) || d_clock_frequency <= 0.0) {
        throw std::invalid_argument("clock_frequency must be finite and > 0");
    }

    const std::size_t required = static_cast<std::size_t>(d_num_channels);
    if (d_center_frequencies.size() < required || d_gain_values.size() < required ||
        d_gain_types.size() < required || d_ports.size() < required) {
        throw std::invalid_argument(
            "center_frequencies, gain_values, gain_types and ports must contain "
            "at least num_channels entries");
    }

    d_center_frequencies.resize(required);
    d_gain_values.resize(required);
    d_gain_types.resize(required);
    d_ports.resize(required);

    for (int channel_index = 0; channel_index < d_num_channels; ++channel_index) {
        const std::size_t index = static_cast<std::size_t>(channel_index);
        if (!std::isfinite(d_center_frequencies[index]) ||
            d_center_frequencies[index] <= 0.0) {
            throw std::invalid_argument("each center frequency must be finite and > 0");
        }
        if (!std::isfinite(d_gain_values[index])) {
            throw std::invalid_argument("each gain value must be finite");
        }

        d_gain_types[index] = normalize_token(d_gain_types[index]);
        d_ports[index] = normalize_token(d_ports[index]);
        require_token(d_gain_types[index],
                      { "power_dbm", "normalized" },
                      "gain_type");
        require_token(d_ports[index], { "tx" }, "port");

        if (d_gain_types[index] == "normalized" &&
            (d_gain_values[index] < 0.0 || d_gain_values[index] > 1.0)) {
            throw std::invalid_argument(
                "normalized gain values must be in the range 0.0..1.0");
        }
    }

    d_buffers.resize(k_buffer_count);
    d_buffer_generations.assign(k_buffer_count, 1);
    d_buffer_points.assign(k_buffer_count, d_tx_points);
    for (std::size_t index = 0; index < d_buffers.size(); ++index) {
        resize_buffer_exact_locked(index, d_tx_points);
    }

    d_logger->info(
        "HTRA TX frame geometry: sample_rate={} Hz, points_per_frame={}, "
        "target_frame_ms={}, min_points={}, max_points={}",
        d_sample_rate,
        d_tx_points,
        k_target_frame_seconds * 1000.0,
        k_min_tx_points,
        k_max_tx_points);
}

htra_sink_impl::~htra_sink_impl()
{
    stop();
}

std::size_t htra_sink_impl::calculate_tx_points(double sample_rate) noexcept
{
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return k_min_tx_points;
    }

    const double requested = sample_rate * k_target_frame_seconds;
    if (requested <= static_cast<double>(k_min_tx_points)) {
        return k_min_tx_points;
    }
    if (requested >= static_cast<double>(k_max_tx_points)) {
        return k_max_tx_points;
    }
    return static_cast<std::size_t>(std::llround(requested));
}

std::size_t htra_sink_impl::aggregate_int16_count(std::size_t points) const noexcept
{
    return points * k_int16_per_iq *
           static_cast<std::size_t>(d_num_channels);
}

void htra_sink_impl::resize_buffer_exact_locked(std::size_t buffer_index,
                                                std::size_t points)
{
    if (buffer_index >= d_buffers.size()) {
        return;
    }

    const std::size_t required = aggregate_int16_count(points);
    auto& buffer = d_buffers[buffer_index];

    if (buffer.size() != required) {
        /*
         * swap() intentionally releases a previous larger allocation so the
         * host memory footprint follows the current sample-rate-derived frame
         * size instead of retaining the old 2M-point capacity indefinitely.
         */
        std::vector<int16_t> replacement(required);
        buffer.swap(replacement);
    }

    d_buffer_points[buffer_index] = points;
}

void htra_sink_impl::resize_free_buffers_locked(std::size_t points)
{
    for (const std::size_t buffer_index : d_free_buffers) {
        resize_buffer_exact_locked(buffer_index, points);
    }
}

std::string htra_sink_impl::worker_path() const
{
    const char* override_path = std::getenv("HTRA_TX_WORKER");
    if (override_path != nullptr && override_path[0] != '\0') {
        return std::string(override_path);
    }
    return std::string(HTRA_TX_WORKER_PATH);
}

std::string htra_sink_impl::expected_calfile_directory() const
{
    return directory_name(worker_path()) + "/CalFile";
}

bool htra_sink_impl::validate_calfile_directory(const std::string& directory) const
{
    return !directory.empty() && file_exists(directory + "/132.ini");
}

void htra_sink_impl::reset_buffer_pool_locked()
{
    d_free_buffers.clear();
    d_ready_buffers.clear();
    for (std::size_t index = 0; index < d_buffers.size(); ++index) {
        resize_buffer_exact_locked(index, d_tx_points);
        d_free_buffers.push_back(index);
        d_buffer_generations[index] = d_config_generation.load();
    }
    d_current_buffer = k_no_buffer;
    d_current_fill_points = 0;
}

void htra_sink_impl::flush_queued_iq_locked(std::uint64_t new_generation)
{
    if (d_current_buffer != k_no_buffer) {
        d_free_buffers.push_back(d_current_buffer);
        d_current_buffer = k_no_buffer;
        d_current_fill_points = 0;
    }

    while (!d_ready_buffers.empty()) {
        d_free_buffers.push_back(d_ready_buffers.front());
        d_ready_buffers.pop_front();
    }

    for (std::size_t index = 0; index < d_buffer_generations.size(); ++index) {
        d_buffer_generations[index] = new_generation;
    }
}

bool htra_sink_impl::wait_for_worker_ready_locked(int timeout_ms)
{
    if (d_status_fd < 0) {
        return false;
    }

    struct pollfd descriptor;
    descriptor.fd = d_status_fd;
    descriptor.events = POLLIN | POLLHUP;
    descriptor.revents = 0;

    const int poll_result = ::poll(&descriptor, 1, timeout_ms);
    if (poll_result <= 0) {
        if (poll_result == 0) {
            d_logger->error("Timed out waiting for H2 TX worker startup");
        } else {
            d_logger->error("poll() failed while waiting for H2 TX worker: {}",
                            std::strerror(errno));
        }
        return false;
    }

    std::string line;
    char character = '\0';
    while (line.size() < 1024) {
        const ssize_t count = ::read(d_status_fd, &character, 1);
        if (count == 1) {
            if (character == '\n') {
                break;
            }
            line.push_back(character);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        break;
    }

    ::close(d_status_fd);
    d_status_fd = -1;

    if (line == "READY") {
        return true;
    }

    if (line.empty()) {
        d_logger->error("H2 TX worker exited before reporting readiness");
    } else {
        d_logger->error("H2 TX worker startup failed: {}", line);
    }
    return false;
}

bool htra_sink_impl::spawn_worker_locked()
{
    const std::string path = worker_path();
    if (::access(path.c_str(), X_OK) != 0) {
        d_logger->error("H2 TX worker is not executable: {}", path);
        return false;
    }

    int data_socket[2] = { -1, -1 };
    int control_socket[2] = { -1, -1 };
    int status_pipe[2] = { -1, -1 };

    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, data_socket) != 0) {
        d_logger->error("data socketpair() failed: {}", std::strerror(errno));
        return false;
    }

    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, control_socket) != 0) {
        d_logger->error("control socketpair() failed: {}", std::strerror(errno));
        ::close(data_socket[0]);
        ::close(data_socket[1]);
        return false;
    }

    if (::pipe(status_pipe) != 0) {
        d_logger->error("pipe() failed: {}", std::strerror(errno));
        ::close(data_socket[0]);
        ::close(data_socket[1]);
        ::close(control_socket[0]);
        ::close(control_socket[1]);
        return false;
    }

    if (!set_close_on_exec(data_socket[0]) ||
        !set_close_on_exec(control_socket[0]) ||
        !set_close_on_exec(status_pipe[0])) {
        d_logger->error("Unable to set close-on-exec on H2 worker parent descriptors");
        ::close(data_socket[0]);
        ::close(data_socket[1]);
        ::close(control_socket[0]);
        ::close(control_socket[1]);
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        return false;
    }

    std::vector<std::string> arguments;
    arguments.push_back(path);
    arguments.push_back("--data-fd");
    arguments.push_back(std::to_string(data_socket[1]));
    arguments.push_back("--status-fd");
    arguments.push_back(std::to_string(status_pipe[1]));
    arguments.push_back("--control-fd");
    arguments.push_back(std::to_string(control_socket[1]));
    arguments.push_back("--physical-interface");
    arguments.push_back(d_physical_interface);
    arguments.push_back("--device-number");
    arguments.push_back(std::to_string(d_device_number));
    arguments.push_back("--ip-address");
    arguments.push_back(d_ip_address);
    arguments.push_back("--first-channel-index");
    arguments.push_back(std::to_string(d_first_channel_index));
    arguments.push_back("--num-channels");
    arguments.push_back(std::to_string(d_num_channels));
    arguments.push_back("--sample-rate");
    arguments.push_back(std::to_string(d_sample_rate));
    arguments.push_back("--gnss-antenna");
    arguments.push_back(d_gnss_antenna);
    arguments.push_back("--clock-source");
    arguments.push_back(d_clock_source);
    arguments.push_back("--clock-frequency");
    arguments.push_back(std::to_string(d_clock_frequency));
    arguments.push_back("--trigger-source");
    arguments.push_back(d_trigger_source);
    arguments.push_back("--trigger-action");
    arguments.push_back(d_trigger_action);
    arguments.push_back("--trigger-edge");
    arguments.push_back(d_trigger_edge);
    arguments.push_back("--trigger-out-enable");
    arguments.push_back(d_trigger_out_enable ? "1" : "0");
    arguments.push_back("--trigger-out-action");
    arguments.push_back(d_trigger_out_action);
    arguments.push_back("--trigger-out-edge");
    arguments.push_back(d_trigger_out_edge);
    arguments.push_back("--lo-mode");
    arguments.push_back(d_lo_mode);
    arguments.push_back("--center-frequencies");
    arguments.push_back(join_doubles(d_center_frequencies, d_num_channels));
    arguments.push_back("--gain-values");
    arguments.push_back(join_doubles(d_gain_values, d_num_channels));
    arguments.push_back("--gain-types");
    arguments.push_back(join_strings(d_gain_types, d_num_channels));
    arguments.push_back("--ports");
    arguments.push_back(join_strings(d_ports, d_num_channels));
    arguments.push_back("--points");
    arguments.push_back(std::to_string(d_tx_points));
    arguments.push_back("--initial-generation");
    arguments.push_back(std::to_string(d_config_generation.load()));

    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (auto& argument : arguments) {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);

    std::vector<std::string> environment = build_worker_environment();
    std::vector<char*> envp;
    envp.reserve(environment.size() + 1);
    for (auto& entry : environment) {
        envp.push_back(const_cast<char*>(entry.c_str()));
    }
    envp.push_back(nullptr);

    pid_t child_pid = -1;
    const int spawn_result =
        ::posix_spawn(&child_pid, path.c_str(), nullptr, nullptr, argv.data(), envp.data());

    ::close(data_socket[1]);
    ::close(control_socket[1]);
    ::close(status_pipe[1]);

    if (spawn_result != 0) {
        d_logger->error("posix_spawn() failed for {}: {}",
                        path,
                        std::strerror(spawn_result));
        ::close(data_socket[0]);
        ::close(control_socket[0]);
        ::close(status_pipe[0]);
        return false;
    }

    d_worker_pid = child_pid;
    d_data_fd = data_socket[0];
    d_control_fd = control_socket[0];
    d_status_fd = status_pipe[0];

    if (!wait_for_worker_ready_locked(15000)) {
        stop_worker_locked();
        return false;
    }

    d_logger->info(
        "H2 TX worker ready: pid={}, channels={}, transfer_points_per_channel={}, "
        "input_type={}",
        static_cast<long>(d_worker_pid),
        d_num_channels,
        d_tx_points,
        d_input_type);
    return true;
}

bool htra_sink_impl::wait_for_worker_exit_locked(int timeout_ms)
{
    if (d_worker_pid <= 0) {
        return true;
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (std::chrono::steady_clock::now() < deadline) {
        int status = 0;
        const pid_t result = ::waitpid(d_worker_pid, &status, WNOHANG);
        if (result == d_worker_pid) {
            if (WIFEXITED(status)) {
                const int exit_code = WEXITSTATUS(status);
                if (exit_code != 0) {
                    d_logger->warn("H2 TX worker exited with code {}", exit_code);
                }
            } else if (WIFSIGNALED(status)) {
                d_logger->error("H2 TX worker terminated by signal {}", WTERMSIG(status));
            }
            d_worker_pid = -1;
            return true;
        }
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ECHILD) {
                d_worker_pid = -1;
                return true;
            }
            d_logger->warn("waitpid() failed: {}", std::strerror(errno));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

void htra_sink_impl::stop_worker_locked()
{
    d_running.store(false);
    d_writer_stop.store(true);
    d_queue_not_empty.notify_all();
    d_queue_not_full.notify_all();

    /*
     * Do not cut the data socket while writer_loop() may be in the middle of a
     * frame. Once a frame header has started, send_data_bytes() completes that
     * frame so the worker sees EOF only on a clean frame boundary.
     */
    if (d_writer_thread.joinable()) {
        d_writer_thread.join();
    }

    if (d_data_fd >= 0) {
        ::shutdown(d_data_fd, SHUT_WR);
    }
    {
        std::lock_guard<std::mutex> control_lock(d_control_mutex);
        if (d_control_fd >= 0) {
            ::shutdown(d_control_fd, SHUT_WR);
        }
    }

    if (d_data_fd >= 0) {
        ::close(d_data_fd);
        d_data_fd = -1;
    }

    {
        std::lock_guard<std::mutex> control_lock(d_control_mutex);
        if (d_control_fd >= 0) {
            ::close(d_control_fd);
            d_control_fd = -1;
        }
    }

    if (d_status_fd >= 0) {
        ::close(d_status_fd);
        d_status_fd = -1;
    }

    if (d_worker_pid > 0 && !wait_for_worker_exit_locked(5000)) {
        d_logger->warn("H2 TX worker did not exit after EOF; sending SIGTERM");
        ::kill(d_worker_pid, SIGTERM);
        if (!wait_for_worker_exit_locked(2000)) {
            d_logger->error(
                "H2 TX worker did not respond to SIGTERM; sending SIGKILL. "
                "The H2 device may require a short recovery delay or reconnect.");
            ::kill(d_worker_pid, SIGKILL);
            (void)wait_for_worker_exit_locked(2000);
        }
    }

    {
        std::lock_guard<std::mutex> queue_lock(d_queue_mutex);
        reset_buffer_pool_locked();
    }

    d_worker_failed.store(false);
}

bool htra_sink_impl::send_data_bytes(const void* data, std::size_t byte_count)
{
    const char* bytes = static_cast<const char*>(data);
    std::size_t sent_bytes = 0;

    while (sent_bytes < byte_count) {
        const ssize_t count = ::send(d_data_fd,
                                     bytes + sent_bytes,
                                     byte_count - sent_bytes,
                                     MSG_NOSIGNAL);
        if (count > 0) {
            sent_bytes += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (!d_writer_stop.load()) {
            if (count == 0) {
                d_logger->error("H2 TX worker data socket closed unexpectedly");
            } else {
                d_logger->error("Unable to send IQ data to H2 TX worker: {}",
                                std::strerror(errno));
            }
        }
        return false;
    }

    return sent_bytes == byte_count;
}

bool htra_sink_impl::send_control_line(const std::string& line)
{
    std::lock_guard<std::mutex> control_lock(d_control_mutex);
    if (d_control_fd < 0) {
        return false;
    }

    const std::string message = line + "\n";
    std::size_t sent = 0;
    while (sent < message.size()) {
        const ssize_t count = ::send(d_control_fd,
                                     message.data() + sent,
                                     message.size() - sent,
                                     MSG_NOSIGNAL);
        if (count > 0) {
            sent += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        d_logger->error("Unable to send runtime configuration to H2 TX worker: {}",
                        std::strerror(errno));
        return false;
    }
    return true;
}

bool htra_sink_impl::publish_runtime_configuration(std::uint64_t generation,
                                                   const std::string& reason)
{
    double sample_rate = 0.0;
    std::vector<double> center_frequencies;
    std::vector<double> gain_values;

    {
        std::lock_guard<std::mutex> config_lock(d_config_mutex);
        sample_rate = d_sample_rate;
        center_frequencies = d_center_frequencies;
        gain_values = d_gain_values;
    }

    const std::size_t tx_points = calculate_tx_points(sample_rate);

    std::ostringstream command;
    command << std::setprecision(17)
            << "CONFIG " << generation << ' ' << sample_rate << ' '
            << tx_points << ' '
            << join_doubles(center_frequencies, d_num_channels) << ' '
            << join_doubles(gain_values, d_num_channels);

    if (!send_control_line(command.str())) {
        return false;
    }

    d_logger->info(
        "Runtime TX update requested: generation={}, reason={}, sample_rate={} Hz, "
        "points_per_frame={}, center_frequency={} Hz, gain_value={}",
        generation,
        reason,
        sample_rate,
        tx_points,
        center_frequencies.empty() ? 0.0 : center_frequencies.front(),
        gain_values.empty() ? 0.0 : gain_values.front());
    return true;
}

void htra_sink_impl::runtime_configuration_changed(const std::string& reason)
{
    const std::uint64_t generation = d_config_generation.fetch_add(1) + 1;

    double sample_rate = 0.0;
    {
        std::lock_guard<std::mutex> config_lock(d_config_mutex);
        sample_rate = d_sample_rate;
    }

    const std::size_t new_tx_points = calculate_tx_points(sample_rate);
    std::size_t previous_tx_points = new_tx_points;

    {
        std::lock_guard<std::mutex> queue_lock(d_queue_mutex);
        previous_tx_points = d_tx_points;

        /*
         * Discard any partial/queued old-generation IQ before changing frame
         * geometry. A buffer already being written to the worker is not in the
         * free/ready queues; writer_loop() keeps its own point count and resizes
         * that buffer after the old frame finishes.
         */
        flush_queued_iq_locked(generation);
        d_tx_points = new_tx_points;
        resize_free_buffers_locked(d_tx_points);
    }
    d_queue_not_full.notify_all();

    if (previous_tx_points != new_tx_points) {
        const double frame_ms =
            (static_cast<double>(new_tx_points) / sample_rate) * 1000.0;
        d_logger->info(
            "HTRA TX frame geometry changed: {} -> {} points, sample_rate={} Hz, "
            "frame_time_ms={}",
            previous_tx_points,
            new_tx_points,
            sample_rate,
            frame_ms);
    }

    if (d_running.load() && !d_worker_failed.load()) {
        if (!publish_runtime_configuration(generation, reason)) {
            d_worker_failed.store(true);
            d_running.store(false);
            d_writer_stop.store(true);
            if (d_data_fd >= 0) {
                ::shutdown(d_data_fd, SHUT_RDWR);
            }
            d_queue_not_empty.notify_all();
            d_queue_not_full.notify_all();
        }
    }
}

void htra_sink_impl::writer_loop()
{
    while (!d_writer_stop.load()) {
        std::size_t buffer_index = k_no_buffer;
        std::uint64_t buffer_generation = 1;
        std::size_t buffer_points = 0;

        {
            std::unique_lock<std::mutex> lock(d_queue_mutex);
            d_queue_not_empty.wait(lock, [this]() {
                return d_writer_stop.load() || !d_ready_buffers.empty();
            });

            if (d_writer_stop.load()) {
                break;
            }

            buffer_index = d_ready_buffers.front();
            d_ready_buffers.pop_front();
            buffer_generation = d_buffer_generations[buffer_index];
            buffer_points = d_buffer_points[buffer_index];
        }

        /*
         * Prefix every IQ frame with generation and point count. The worker can
         * therefore receive a new frame geometry immediately after a runtime
         * sample-rate change without assuming a process-wide fixed byte count.
         */
        const std::uint32_t wire_points = static_cast<std::uint32_t>(buffer_points);
        bool success = send_data_bytes(&buffer_generation, sizeof(buffer_generation));
        if (success) {
            success = send_data_bytes(&wire_points, sizeof(wire_points));
        }
        if (success) {
            success = send_data_bytes(d_buffers[buffer_index].data(),
                                      aggregate_int16_count(buffer_points) *
                                          sizeof(int16_t));
        }

        {
            std::lock_guard<std::mutex> lock(d_queue_mutex);
            /*
             * A runtime sample-rate change may have happened while this buffer
             * was in flight. Resize it to the newest geometry before returning
             * it to the free pool so retained capacity also follows d_tx_points.
             */
            resize_buffer_exact_locked(buffer_index, d_tx_points);
            d_buffer_generations[buffer_index] = d_config_generation.load();
            d_free_buffers.push_back(buffer_index);
        }
        d_queue_not_full.notify_all();

        if (!success) {
            if (!d_writer_stop.load()) {
                d_worker_failed.store(true);
                d_running.store(false);
                d_writer_stop.store(true);
                d_queue_not_empty.notify_all();
                d_queue_not_full.notify_all();
            }
            break;
        }
    }
}

int16_t htra_sink_impl::float_to_i16(float sample) noexcept
{
    if (!std::isfinite(sample)) {
        return 0;
    }
    const float clipped = std::max(-1.0f, std::min(1.0f, sample));
    const float scaled = clipped * 32767.0f;
    if (scaled >= 32767.0f) {
        return 32767;
    }
    if (scaled <= -32767.0f) {
        return -32767;
    }
    return static_cast<int16_t>(scaled);
}

bool htra_sink_impl::start()
{
    std::lock_guard<std::mutex> lifecycle_lock(d_lifecycle_mutex);

    if (d_running.load()) {
        return true;
    }

    const std::string cal_dir = expected_calfile_directory();
    if (!validate_calfile_directory(cal_dir)) {
        d_logger->error(
            "H2 CalFile is missing required 132.ini in {}. Run ./CopyCalFile.sh "
            "from the gr-htra source directory.",
            cal_dir);
        return false;
    }

    d_config_generation.store(1);
    {
        std::lock_guard<std::mutex> queue_lock(d_queue_mutex);
        reset_buffer_pool_locked();
    }

    d_writer_stop.store(false);
    d_worker_failed.store(false);

    d_logger->info("Starting HTRA: IQ Sink via {} with {} channel(s)",
                   d_physical_interface,
                   d_num_channels);

    if (!spawn_worker_locked()) {
        return false;
    }

    d_running.store(true);
    try {
        d_writer_thread = std::thread(&htra_sink_impl::writer_loop, this);
    } catch (const std::exception& error) {
        d_logger->error("Unable to start HTRA IPC writer thread: {}", error.what());
        stop_worker_locked();
        return false;
    }

    return true;
}

bool htra_sink_impl::stop()
{
    std::lock_guard<std::mutex> lifecycle_lock(d_lifecycle_mutex);

    if (!d_running.load() && d_worker_pid <= 0 && !d_writer_thread.joinable()) {
        return true;
    }

    d_logger->info("Stopping HTRA: IQ Sink and isolated H2 TX worker");
    stop_worker_locked();
    d_logger->info("HTRA: IQ Sink stopped");
    return true;
}

void htra_sink_impl::set_sample_rate(double sample_rate)
{
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0 ||
        sample_rate > k_max_stream_sample_rate) {
        throw std::invalid_argument(
            "sample_rate must be finite, > 0 and <= 62.5 MS/s");
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> config_lock(d_config_mutex);
        if (d_sample_rate != sample_rate) {
            d_sample_rate = sample_rate;
            changed = true;
        }
    }

    if (changed) {
        runtime_configuration_changed("sample_rate");
    }
}

void htra_sink_impl::set_center_freq(int channel_index, double center_freq)
{
    if (channel_index < 0 || channel_index >= d_num_channels) {
        throw std::out_of_range("channel_index is outside the enabled channel range");
    }
    if (!std::isfinite(center_freq) || center_freq <= 0.0) {
        throw std::invalid_argument("center_freq must be finite and > 0");
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> config_lock(d_config_mutex);
        const std::size_t index = static_cast<std::size_t>(channel_index);
        if (d_center_frequencies[index] != center_freq) {
            d_center_frequencies[index] = center_freq;
            changed = true;
        }
    }

    if (changed) {
        runtime_configuration_changed("center_frequency");
    }
}

void htra_sink_impl::set_gain_value(int channel_index, double gain_value)
{
    if (channel_index < 0 || channel_index >= d_num_channels) {
        throw std::out_of_range("channel_index is outside the enabled channel range");
    }
    if (!std::isfinite(gain_value)) {
        throw std::invalid_argument("gain_value must be finite");
    }

    {
        std::lock_guard<std::mutex> config_lock(d_config_mutex);
        const std::size_t index = static_cast<std::size_t>(channel_index);
        if (d_gain_types[index] == "normalized" &&
            (gain_value < 0.0 || gain_value > 1.0)) {
            throw std::invalid_argument(
                "normalized gain_value must be in the range 0.0..1.0");
        }
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> config_lock(d_config_mutex);
        const std::size_t index = static_cast<std::size_t>(channel_index);
        if (d_gain_values[index] != gain_value) {
            d_gain_values[index] = gain_value;
            changed = true;
        }
    }

    if (changed) {
        runtime_configuration_changed("output_level");
    }
}

void htra_sink_impl::refresh_stream()
{
    runtime_configuration_changed("iq_refresh");
}

int htra_sink_impl::work(int noutput_items,
                         gr_vector_const_void_star& input_items,
                         gr_vector_void_star& output_items)
{
    (void)output_items;

    if (noutput_items <= 0) {
        return 0;
    }

    if (!d_running.load() || d_worker_failed.load()) {
        return WORK_DONE;
    }

    int consumed = 0;

    while (consumed < noutput_items) {
        std::unique_lock<std::mutex> lock(d_queue_mutex);

        if (d_current_buffer == k_no_buffer) {
            d_queue_not_full.wait(lock, [this]() {
                return !d_running.load() || d_worker_failed.load() ||
                       !d_free_buffers.empty();
            });

            if (!d_running.load() || d_worker_failed.load()) {
                return consumed > 0 ? consumed : WORK_DONE;
            }

            d_current_buffer = d_free_buffers.front();
            d_free_buffers.pop_front();
            d_current_fill_points = 0;
            resize_buffer_exact_locked(d_current_buffer, d_tx_points);
            d_buffer_generations[d_current_buffer] = d_config_generation.load();
        }

        const std::size_t current_points = d_buffer_points[d_current_buffer];
        const std::size_t available_points = current_points - d_current_fill_points;
        const std::size_t requested_points =
            static_cast<std::size_t>(noutput_items - consumed);
        const std::size_t copy_points = std::min(available_points, requested_points);

        auto& aggregate_buffer = d_buffers[d_current_buffer];
        const std::size_t channel_stride = current_points * k_int16_per_iq;

        for (int channel_index = 0; channel_index < d_num_channels; ++channel_index) {
            const std::size_t channel_offset =
                static_cast<std::size_t>(channel_index) * channel_stride;
            const std::size_t destination_offset =
                channel_offset + d_current_fill_points * k_int16_per_iq;

            if (d_input_type == "fc32") {
                const auto* input =
                    static_cast<const gr_complex*>(input_items[channel_index]) + consumed;
                int16_t* output = aggregate_buffer.data() + destination_offset;

                for (std::size_t index = 0; index < copy_points; ++index) {
                    output[index * k_int16_per_iq] =
                        float_to_i16(input[index].real());
                    output[index * k_int16_per_iq + 1] =
                        float_to_i16(input[index].imag());
                }
            } else {
                const auto* input =
                    static_cast<const int16_t*>(input_items[channel_index]);
                const std::size_t source_offset =
                    static_cast<std::size_t>(consumed) * k_int16_per_iq;
                std::copy(input + source_offset,
                          input + source_offset + copy_points * k_int16_per_iq,
                          aggregate_buffer.begin() +
                              static_cast<std::ptrdiff_t>(destination_offset));
            }
        }

        d_current_fill_points += copy_points;
        consumed += static_cast<int>(copy_points);

        if (d_current_fill_points == current_points) {
            d_ready_buffers.push_back(d_current_buffer);
            d_current_buffer = k_no_buffer;
            d_current_fill_points = 0;
            lock.unlock();
            d_queue_not_empty.notify_one();
        }
    }

    return consumed;
}

} // namespace htra
} // namespace gr
