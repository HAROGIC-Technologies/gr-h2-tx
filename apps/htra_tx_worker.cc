/* -*- c++ -*- */
/*
 * Copyright 2026 HAROGIC.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <h2_api.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <unistd.h>
#include <sys/socket.h>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{ false };

/* Forward declarations used by the shutdown helper below. */
void log_info(const std::string& message);
void log_warning(const std::string& message);
void log_error(const std::string& message);

constexpr int H2_USB_TOTAL_COOLDOWN_MS = 3000;
constexpr int H2_USB_STOP_SETTLE_MS = 500;
constexpr int H2_USB_COOLDOWN_LOG_STEP_MS = 500;

/*
 * Streaming pipeline buffering.
 *
 * H2 stream mode is limited to 62.5 MS/s. The transfer point count follows
 * sample rate so a frame represents about 250 ms at low/mid rates, while the
 * point count stays inside the range already exercised by the vendor example
 * (250k) and this OOT module (2M):
 *
 *   points = clamp(sample_rate * 0.25 s, 250000, 2000000)
 *
 * The worker keeps a bounded four-frame host queue. Three complete frames are
 * prebuffered before the first tx_send_stream() call, so startup jitter margin
 * remains three frames while the actual memory footprint scales with sample
 * rate. Runtime reconfiguration carries the new frame point count together
 * with the generation ID.
 */
constexpr double H2_TX_MAX_STREAM_SAMPLE_RATE = 62.5e6;
constexpr double H2_TX_TARGET_FRAME_SECONDS = 0.25;
constexpr std::size_t H2_TX_MIN_TRANSFER_POINTS = 250000;
constexpr std::size_t H2_TX_MAX_TRANSFER_POINTS = 2000000;
constexpr std::size_t H2_TX_FRAME_QUEUE_DEPTH = 4;
constexpr std::size_t H2_TX_PREBUFFER_FRAMES = 3;
constexpr int H2_TX_RUNTIME_DEBOUNCE_MS = 40;

std::string usb_cooldown_path(int device_number);
void arm_usb_cooldown(int device_number);
void wait_for_usb_cooldown(int device_number);
void clear_usb_cooldown(int device_number);

int shutdown_h2_device(
    void** device,
    const std::vector<channel*>& channels,
    bool usb_interface,
    int device_number)
{
    if (device == nullptr || *device == nullptr) {
        return STATUS_NOERROR;
    }

    int first_required_error = STATUS_NOERROR;

    auto record_required_status =
        [&first_required_error](int status,
                                const std::string& operation,
                                const std::string& success_message) {
            if (status == STATUS_NOERROR) {
                if (!success_message.empty()) {
                    log_info(success_message);
                }
                return;
            }

            if (status > 0) {
                log_warning(operation + " returned warning status=" +
                            std::to_string(status));
                return;
            }

            log_warning(operation + " failed, status=" +
                        std::to_string(status) +
                        "; continuing shutdown");

            if (first_required_error == STATUS_NOERROR) {
                first_required_error = status;
            }
        };

    /*
     * 1. Disable RF/MOD output first.
     *
     * This is deliberately performed before channel_stop() so that the RF
     * signal disappears as early as possible when GNU Radio is stopped.
     */
    for (std::size_t i = 0; i < channels.size(); ++i) {
        channel* ch = channels[i];
        if (ch == nullptr) {
            continue;
        }

        const int status = tx_config_output(ch, STATE_OFF, STATE_OFF);
        record_required_status(
            status,
            "tx_config_output(OFF, OFF) on channel " + std::to_string(i),
            std::string());
    }

    /* 2. Stop every selected TX channel. */
    for (std::size_t i = 0; i < channels.size(); ++i) {
        channel* ch = channels[i];
        if (ch == nullptr) {
            continue;
        }

        const int status = channel_stop(ch);
        record_required_status(
            status,
            "channel_stop() on channel " + std::to_string(i),
            std::string());
    }

    /*
     * 3. Clear downloaded waveform storage as a best-effort cleanup.
     *
     * HTRA: IQ Sink uses tx_config_stream()/tx_send_stream(), not playback
     * waveform download. Therefore a failure here is reported, but it does
     * NOT prevent device_close() and does not by itself make shutdown fail.
     */
    {
        const int status = tx_clear_waveform(device);
        if (status == STATUS_NOERROR) {
            /* Successful best-effort cleanup is intentionally silent. */
        } else if (status > 0) {
            log_warning("tx_clear_waveform() returned warning status=" +
                        std::to_string(status));
        } else {
            log_warning("tx_clear_waveform() failed, status=" +
                        std::to_string(status) +
                        "; continuing device shutdown");
        }
    }

    /* 4. Always close the device, even if previous cleanup calls failed. */
    {
        const int status = device_close(device);
        record_required_status(status,
                               "device_close()",
                               "H2 device closed successfully");

        /*
         * Once device_close() reports success, the local handle must never be
         * reused.  The worker is about to exit anyway, but nulling it makes
         * the ownership state explicit and protects future refactoring.
         */
        if (status == STATUS_NOERROR) {
            *device = nullptr;
        }
    }

    /*
     * The H2 USB/firmware needs about 3 seconds after device_close() before
     * another device_open_usb() is reliable.  Do not keep GNU Radio blocked
     * for the whole interval: wait only 500 ms here, record the remaining
     * cooldown in /tmp, and enforce the rest at the next open.
     */
    if (usb_interface) {
        arm_usb_cooldown(device_number);
        std::this_thread::sleep_for(
            std::chrono::milliseconds(H2_USB_STOP_SETTLE_MS));
    }

    return first_required_error;
}


std::string usb_cooldown_path(int device_number)
{
    return "/tmp/htra_h2_usb_device_" + std::to_string(device_number) +
           "_ready_at_ms";
}

static long long now_epoch_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void arm_usb_cooldown(int device_number)
{
    const long long ready_at_ms = now_epoch_ms() + H2_USB_TOTAL_COOLDOWN_MS;
    const std::string path = usb_cooldown_path(device_number);

    std::ofstream output(path, std::ios::trunc);
    if (!output) {
        log_warning("Unable to write H2 USB cooldown marker: " + path);
        return;
    }

    output << ready_at_ms << '\n';
}

void clear_usb_cooldown(int device_number)
{
    const std::string path = usb_cooldown_path(device_number);
    (void)::unlink(path.c_str());
}

void wait_for_usb_cooldown(int device_number)
{
    const std::string path = usb_cooldown_path(device_number);
    std::ifstream input(path);
    if (!input) {
        return;
    }

    long long ready_at_ms = 0;
    input >> ready_at_ms;
    input.close();

    if (ready_at_ms <= 0) {
        clear_usb_cooldown(device_number);
        return;
    }

    long long remaining_ms = ready_at_ms - now_epoch_ms();
    if (remaining_ms <= 0) {
        clear_usb_cooldown(device_number);
        return;
    }

    log_info("H2 USB device " + std::to_string(device_number) +
             " is still in post-close recovery; waiting before device_open_usb()");

    while (remaining_ms > 0 && !g_stop_requested.load()) {
        const int sleep_ms = static_cast<int>(std::min<long long>(
            remaining_ms, H2_USB_COOLDOWN_LOG_STEP_MS));

        log_info("H2 USB cooldown: " + std::to_string(remaining_ms) +
                 " ms remaining");

        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        remaining_ms = ready_at_ms - now_epoch_ms();
    }

    if (!g_stop_requested.load()) {
        log_info("H2 USB cooldown complete; opening device now");
    }

    clear_usb_cooldown(device_number);
}

struct options
{
    int data_fd = -1;
    int control_fd = -1;
    int status_fd = -1;

    std::string physical_interface = "usb";
    int device_number = 0;
    std::string ip_address = "192.168.1.100";

    int first_channel_index = 0;
    int num_channels = 1;
    double sample_rate = 1e6;

    std::string gnss_antenna = "internal";
    std::string clock_source = "internal";
    double clock_frequency = 100e6;

    std::string trigger_source = "bus";
    std::string trigger_action = "sweep";
    std::string trigger_edge = "rising";

    bool trigger_out_enable = false;
    std::string trigger_out_action = "sweep";
    std::string trigger_out_edge = "rising";

    std::string lo_mode = "auto";
    std::vector<double> center_frequencies{ 100e6 };
    std::vector<double> gain_values{ -40.0 };
    std::vector<std::string> gain_types{ "power_dbm" };
    std::vector<std::string> ports{ "tx" };

    std::size_t points = 0;
    std::uint64_t initial_generation = 1;
};

struct runtime_configuration
{
    std::uint64_t generation = 1;
    double sample_rate = 1e6;
    std::size_t points = H2_TX_MIN_TRANSFER_POINTS;
    std::vector<double> center_frequencies;
    std::vector<double> gain_values;
};

struct level_range
{
    double minimum = -120.0;
    double maximum = 30.0;
    bool from_file = false;
};

void signal_handler(int)
{
    g_stop_requested.store(true);
}

void log_info(const std::string& message)
{
    std::cerr << "htra_tx_worker:info: " << message << std::endl;
}

void log_warning(const std::string& message)
{
    std::cerr << "htra_tx_worker:warning: " << message << std::endl;
}

void log_error(const std::string& message)
{
    std::cerr << "htra_tx_worker:error: " << message << std::endl;
}

bool write_all(int fd, const char* data, std::size_t size)
{
    std::size_t written = 0;
    while (written < size) {
        const ssize_t count = ::write(fd, data + written, size - written);
        if (count > 0) {
            written += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

void send_status(int fd, const std::string& message)
{
    if (fd < 0) {
        return;
    }
    const std::string line = message + "\n";
    (void)write_all(fd, line.data(), line.size());
}

std::string executable_directory()
{
    char executable[4096] = {};
    const ssize_t count =
        ::readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (count <= 0) {
        return std::string();
    }
    executable[count] = '\0';
    const std::string path(executable);
    const std::string::size_type slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return std::string();
    }
    return slash == 0 ? std::string("/") : path.substr(0, slash);
}

bool file_exists(const std::string& path)
{
    std::ifstream file(path);
    return file.good();
}

bool validate_calfile_directory(const std::string& directory)
{
    return !directory.empty() && file_exists(directory + "/132.ini");
}

std::string trim(const std::string& value)
{
    const std::string::size_type first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return std::string();
    }
    const std::string::size_type last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string normalize_token(std::string value)
{
    value = trim(value);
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

template <typename T>
T parse_number(const std::string& value, const std::string& name);

template <>
int parse_number<int>(const std::string& value, const std::string& name)
{
    std::size_t used = 0;
    const long parsed = std::stol(value, &used, 10);
    if (used != value.size() || parsed < std::numeric_limits<int>::min() ||
        parsed > std::numeric_limits<int>::max()) {
        throw std::invalid_argument("invalid " + name + ": " + value);
    }
    return static_cast<int>(parsed);
}

template <>
std::size_t parse_number<std::size_t>(const std::string& value,
                                      const std::string& name)
{
    std::size_t used = 0;
    const unsigned long long parsed = std::stoull(value, &used, 10);
    if (used != value.size() || parsed == 0 ||
        parsed > std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("invalid " + name + ": " + value);
    }
    return static_cast<std::size_t>(parsed);
}

template <>
double parse_number<double>(const std::string& value, const std::string& name)
{
    std::size_t used = 0;
    const double parsed = std::stod(value, &used);
    if (used != value.size() || !std::isfinite(parsed)) {
        throw std::invalid_argument("invalid " + name + ": " + value);
    }
    return parsed;
}

bool parse_bool(const std::string& value, const std::string& name)
{
    const std::string normalized = normalize_token(value);
    if (normalized == "1" || normalized == "true" || normalized == "on") {
        return true;
    }
    if (normalized == "0" || normalized == "false" || normalized == "off") {
        return false;
    }
    throw std::invalid_argument("invalid " + name + ": " + value);
}

std::vector<std::string> split_csv(const std::string& value)
{
    std::vector<std::string> result;
    std::string current;
    std::istringstream stream(value);
    while (std::getline(stream, current, ',')) {
        result.push_back(trim(current));
    }
    return result;
}

std::vector<double> parse_double_csv(const std::string& value,
                                     const std::string& name)
{
    const std::vector<std::string> fields = split_csv(value);
    std::vector<double> result;
    result.reserve(fields.size());
    for (const std::string& field : fields) {
        result.push_back(parse_number<double>(field, name));
    }
    return result;
}

bool contains(const std::vector<std::string>& values, const std::string& value)
{
    return std::find(values.begin(), values.end(), value) != values.end();
}

void validate_token(const std::string& value,
                    const std::vector<std::string>& allowed,
                    const std::string& name)
{
    if (!contains(allowed, value)) {
        throw std::invalid_argument("unsupported " + name + ": " + value);
    }
}

bool valid_ipv4(const std::string& address)
{
    in_addr parsed{};
    return ::inet_pton(AF_INET, address.c_str(), &parsed) == 1;
}

std::uint64_t parse_generation(const std::string& value, const std::string& name)
{
    std::size_t used = 0;
    const unsigned long long parsed = std::stoull(value, &used, 10);
    if (used != value.size()) {
        throw std::invalid_argument("invalid " + name + ": " + value);
    }
    return static_cast<std::uint64_t>(parsed);
}

std::size_t calculate_tx_points(double sample_rate)
{
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0) {
        return H2_TX_MIN_TRANSFER_POINTS;
    }

    const double requested = sample_rate * H2_TX_TARGET_FRAME_SECONDS;
    if (requested <= static_cast<double>(H2_TX_MIN_TRANSFER_POINTS)) {
        return H2_TX_MIN_TRANSFER_POINTS;
    }
    if (requested >= static_cast<double>(H2_TX_MAX_TRANSFER_POINTS)) {
        return H2_TX_MAX_TRANSFER_POINTS;
    }
    return static_cast<std::size_t>(std::llround(requested));
}

bool valid_tx_points(std::size_t points)
{
    return points >= H2_TX_MIN_TRANSFER_POINTS &&
           points <= H2_TX_MAX_TRANSFER_POINTS;
}

std::size_t aggregate_int16_count(std::size_t points, int num_channels)
{
    return points * 2U * static_cast<std::size_t>(num_channels);
}

void resize_int16_buffer_exact(std::vector<int16_t>* buffer, std::size_t count)
{
    if (buffer == nullptr || buffer->size() == count) {
        return;
    }

    /*
     * swap() releases a previous larger allocation so queue memory follows the
     * sample-rate-derived frame size instead of retaining 2M-point capacity.
     */
    std::vector<int16_t> replacement(count);
    buffer->swap(replacement);
}

options parse_arguments(int argc, char** argv)
{
    options result;

    for (int index = 1; index < argc; ++index) {
        const std::string key(argv[index]);
        if (index + 1 >= argc) {
            throw std::invalid_argument("missing value for " + key);
        }
        const std::string value(argv[++index]);

        if (key == "--data-fd") {
            result.data_fd = parse_number<int>(value, key);
        } else if (key == "--control-fd") {
            result.control_fd = parse_number<int>(value, key);
        } else if (key == "--status-fd") {
            result.status_fd = parse_number<int>(value, key);
        } else if (key == "--physical-interface") {
            result.physical_interface = normalize_token(value);
        } else if (key == "--device-number" || key == "--device-index") {
            result.device_number = parse_number<int>(value, key);
        } else if (key == "--ip-address") {
            result.ip_address = value;
        } else if (key == "--first-channel-index" || key == "--channel-index") {
            result.first_channel_index = parse_number<int>(value, key);
        } else if (key == "--num-channels") {
            result.num_channels = parse_number<int>(value, key);
        } else if (key == "--sample-rate") {
            result.sample_rate = parse_number<double>(value, key);
        } else if (key == "--gnss-antenna") {
            result.gnss_antenna = normalize_token(value);
        } else if (key == "--clock-source") {
            result.clock_source = normalize_token(value);
        } else if (key == "--clock-frequency") {
            result.clock_frequency = parse_number<double>(value, key);
        } else if (key == "--trigger-source") {
            result.trigger_source = normalize_token(value);
        } else if (key == "--trigger-action") {
            result.trigger_action = normalize_token(value);
        } else if (key == "--trigger-edge") {
            result.trigger_edge = normalize_token(value);
        } else if (key == "--trigger-out-enable") {
            result.trigger_out_enable = parse_bool(value, key);
        } else if (key == "--trigger-out-action") {
            result.trigger_out_action = normalize_token(value);
        } else if (key == "--trigger-out-edge") {
            result.trigger_out_edge = normalize_token(value);
        } else if (key == "--lo-mode") {
            result.lo_mode = normalize_token(value);
        } else if (key == "--center-frequencies") {
            result.center_frequencies = parse_double_csv(value, key);
        } else if (key == "--gain-values") {
            result.gain_values = parse_double_csv(value, key);
        } else if (key == "--gain-types") {
            result.gain_types = split_csv(value);
            for (std::string& item : result.gain_types) {
                item = normalize_token(item);
            }
        } else if (key == "--ports") {
            result.ports = split_csv(value);
            for (std::string& item : result.ports) {
                item = normalize_token(item);
            }
        } else if (key == "--points") {
            result.points = parse_number<std::size_t>(value, key);
        } else if (key == "--initial-generation") {
            result.initial_generation = parse_generation(value, key);
        } else {
            throw std::invalid_argument("unknown argument: " + key);
        }
    }

    if (result.data_fd < 0 || result.control_fd < 0 || result.status_fd < 0) {
        throw std::invalid_argument(
            "--data-fd, --control-fd and --status-fd are required");
    }

    validate_token(result.physical_interface, { "usb", "eth" }, "physical interface");
    if (result.physical_interface == "usb" &&
        (result.device_number < 0 || result.device_number > 255)) {
        throw std::invalid_argument("device number must be in range 0..255");
    }
    if (result.physical_interface == "eth" && !valid_ipv4(result.ip_address)) {
        throw std::invalid_argument("invalid IPv4 address: " + result.ip_address);
    }

    if (result.first_channel_index < 0 || result.num_channels < 1 ||
        result.num_channels > MAXCHANNELS ||
        result.first_channel_index + result.num_channels > MAXCHANNELS) {
        throw std::invalid_argument("selected channel range must fit in 0..7");
    }
    if (!std::isfinite(result.sample_rate) || result.sample_rate <= 0.0 ||
        !std::isfinite(result.clock_frequency) || result.clock_frequency <= 0.0) {
        throw std::invalid_argument(
            "sample rate and clock frequency must be finite and > 0");
    }
    if (result.sample_rate > H2_TX_MAX_STREAM_SAMPLE_RATE) {
        throw std::invalid_argument(
            "sample rate exceeds the H2 stream-mode maximum of 62.5 MS/s");
    }

    validate_token(result.gnss_antenna,
                   { "internal", "external" },
                   "GNSS antenna");
    validate_token(result.clock_source,
                   { "internal", "external" },
                   "clock source");
    validate_token(result.trigger_source,
                   { "bus", "external", "xpps" },
                   "trigger source");
    validate_token(result.trigger_action,
                   { "sweep", "hop" },
                   "trigger action");
    validate_token(result.trigger_edge,
                   { "rising", "falling" },
                   "trigger edge");
    validate_token(result.trigger_out_action,
                   { "sweep", "hop" },
                   "trigger output action");
    validate_token(result.trigger_out_edge,
                   { "rising", "falling" },
                   "trigger output edge");
    validate_token(result.lo_mode,
                   { "auto", "low_phase_noise", "low_spur" },
                   "LO mode");

    const std::size_t required = static_cast<std::size_t>(result.num_channels);
    if (result.center_frequencies.size() != required ||
        result.gain_values.size() != required ||
        result.gain_types.size() != required || result.ports.size() != required) {
        throw std::invalid_argument(
            "per-channel parameter lists must contain exactly num_channels entries");
    }

    for (std::size_t index = 0; index < required; ++index) {
        if (result.center_frequencies[index] <= 0.0) {
            throw std::invalid_argument("center frequencies must be > 0");
        }
        validate_token(result.gain_types[index],
                       { "power_dbm", "normalized" },
                       "gain type");
        validate_token(result.ports[index], { "tx" }, "port");
        if (result.gain_types[index] == "normalized" &&
            (result.gain_values[index] < 0.0 || result.gain_values[index] > 1.0)) {
            throw std::invalid_argument("normalized gain must be in range 0..1");
        }
    }
    
    const std::size_t expected_points = calculate_tx_points(result.sample_rate);
    if (result.points == 0) {
        result.points = expected_points;
    }
    if (!valid_tx_points(result.points)) {
        throw std::invalid_argument(
            "H2 stream transfer point count must be in range " +
            std::to_string(H2_TX_MIN_TRANSFER_POINTS) + ".." +
            std::to_string(H2_TX_MAX_TRANSFER_POINTS));
    }
    if (result.points != expected_points) {
        throw std::invalid_argument(
            "H2 stream transfer point count does not match sample-rate-derived "
            "geometry: expected " + std::to_string(expected_points) +
            ", received " + std::to_string(result.points));
    }

    return result;
}

enum class read_result
{
    complete,
    end_of_stream,
    interrupted,
    error
};

read_result read_exact_block(int fd, char* data, std::size_t size)
{
    std::size_t received = 0;
    while (received < size) {
        if (g_stop_requested.load()) {
            return read_result::interrupted;
        }

        const ssize_t count = ::recv(fd, data + received, size - received, 0);
        if (count > 0) {
            received += static_cast<std::size_t>(count);
            continue;
        }
        if (count == 0) {
            return received == 0 ? read_result::end_of_stream : read_result::error;
        }
        if (errno == EINTR) {
            continue;
        }
        return read_result::error;
    }
    return read_result::complete;
}

enum class line_read_result
{
    complete,
    end_of_stream,
    interrupted,
    error
};

line_read_result read_control_line(int fd, std::string* line)
{
    if (line == nullptr) {
        return line_read_result::error;
    }

    line->clear();
    char character = '\0';
    while (line->size() < 4096) {
        if (g_stop_requested.load()) {
            return line_read_result::interrupted;
        }

        const ssize_t count = ::recv(fd, &character, 1, 0);
        if (count == 1) {
            if (character == '\n') {
                return line_read_result::complete;
            }
            if (character != '\r') {
                line->push_back(character);
            }
            continue;
        }
        if (count == 0) {
            return line->empty() ? line_read_result::end_of_stream
                                 : line_read_result::error;
        }
        if (errno == EINTR) {
            continue;
        }
        return line_read_result::error;
    }
    return line_read_result::error;
}

bool parse_runtime_configuration(const std::string& line,
                                 const options& startup,
                                 runtime_configuration* result,
                                 std::string* error)
{
    if (result == nullptr) {
        return false;
    }

    try {
        std::istringstream stream(line);
        std::string command;
        std::string generation_text;
        std::string sample_rate_text;
        std::string points_text;
        std::string center_text;
        std::string gain_text;
        std::string extra;

        stream >> command >> generation_text >> sample_rate_text >> points_text >>
            center_text >> gain_text;
        if (command != "CONFIG" || generation_text.empty() || sample_rate_text.empty() ||
            points_text.empty() || center_text.empty() || gain_text.empty() ||
            (stream >> extra)) {
            throw std::invalid_argument(
                "expected CONFIG <generation> <sample_rate> <points> "
                "<centers_csv> <gains_csv>");
        }

        runtime_configuration parsed;
        parsed.generation = parse_generation(generation_text, "runtime generation");
        parsed.sample_rate = parse_number<double>(sample_rate_text, "runtime sample rate");
        parsed.points = parse_number<std::size_t>(points_text, "runtime points");
        parsed.center_frequencies = parse_double_csv(center_text, "runtime center frequency");
        parsed.gain_values = parse_double_csv(gain_text, "runtime gain value");

        if (parsed.generation == 0) {
            throw std::invalid_argument("runtime generation must be > 0");
        }
        if (!std::isfinite(parsed.sample_rate) || parsed.sample_rate <= 0.0 ||
            parsed.sample_rate > H2_TX_MAX_STREAM_SAMPLE_RATE) {
            throw std::invalid_argument(
                "runtime sample rate must be > 0 and <= 62.5 MS/s");
        }

        const std::size_t expected_points = calculate_tx_points(parsed.sample_rate);
        if (!valid_tx_points(parsed.points) || parsed.points != expected_points) {
            throw std::invalid_argument(
                "runtime points do not match sample-rate-derived frame geometry: "
                "expected " + std::to_string(expected_points) + ", received " +
                std::to_string(parsed.points));
        }

        const std::size_t required = static_cast<std::size_t>(startup.num_channels);
        if (parsed.center_frequencies.size() != required ||
            parsed.gain_values.size() != required) {
            throw std::invalid_argument(
                "runtime per-channel lists must contain exactly num_channels entries");
        }

        for (std::size_t index = 0; index < required; ++index) {
            if (!std::isfinite(parsed.center_frequencies[index]) ||
                parsed.center_frequencies[index] <= 0.0) {
                throw std::invalid_argument(
                    "runtime center frequencies must be finite and > 0");
            }
            if (!std::isfinite(parsed.gain_values[index])) {
                throw std::invalid_argument("runtime gain values must be finite");
            }
            if (startup.gain_types[index] == "normalized" &&
                (parsed.gain_values[index] < 0.0 || parsed.gain_values[index] > 1.0)) {
                throw std::invalid_argument(
                    "runtime normalized gain must be in range 0..1");
            }
        }

        *result = std::move(parsed);
        return true;
    } catch (const std::exception& exception) {
        if (error != nullptr) {
            *error = exception.what();
        }
        return false;
    }
}

bool status_ok(int status, const std::string& operation)
{
    if (status == STATUS_NOERROR) {
        return true;
    }
    if (status > 0) {
        log_warning(operation + " returned warning status=" + std::to_string(status));
        return true;
    }
    log_error(operation + " failed, status=" + std::to_string(status));
    return false;
}

referenceclock_source to_clock_source(const std::string& value)
{
    return value == "external" ? REFCLKSOURCE_EXTERNAL : REFCLKSOURCE_INTERNAL;
}

trigger_source to_trigger_source(const std::string& value)
{
    if (value == "external") {
        return TRIGGER_SOURCE_EXTERNAL;
    }
    if (value == "xpps") {
        return TRIGGER_SOURCE_XPPS;
    }
    return TRIGGER_SOURCE_BUS;
}

trigger_action to_trigger_action(const std::string& value)
{
    return value == "hop" ? TRIGGER_ACTION_HOP : TRIGGER_ACTION_SWEEP;
}

trigger_edge to_trigger_edge(const std::string& value)
{
    return value == "falling" ? TRIGGER_EDGE_FALLING : TRIGGER_EDGE_RISING;
}

lomode to_lo_mode(const std::string& value)
{
    if (value == "low_phase_noise") {
        return LOMODE_LOWPHASENOISE;
    }
    if (value == "low_spur") {
        return LOMODE_LOWSPUR;
    }
    return LOMODE_AUTO;
}

level_range read_level_range(const std::string& cal_directory, uint16_t model)
{
    level_range result;
    const std::string path = cal_directory + "/" + std::to_string(model) + ".ini";
    std::ifstream file(path);
    if (!file) {
        log_warning("Unable to read model level range from " + path +
                    "; using fallback -120..30 dBm");
        return result;
    }

    bool in_level_section = false;
    bool found_min = false;
    bool found_max = false;
    std::string line;

    while (std::getline(file, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            in_level_section = line == "[TX_LEVEL_FIXED]";
            continue;
        }
        if (!in_level_section) {
            continue;
        }

        const std::string::size_type equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        const std::string key = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));
        try {
            if (key == "min") {
                result.minimum = std::stod(value);
                found_min = true;
            } else if (key == "max") {
                result.maximum = std::stod(value);
                found_max = true;
            }
        } catch (const std::exception&) {
            log_warning("Invalid TX_LEVEL_FIXED value in " + path);
        }
    }

    result.from_file = found_min && found_max && result.maximum > result.minimum;
    if (!result.from_file) {
        result.minimum = -120.0;
        result.maximum = 30.0;
        log_warning("Incomplete TX_LEVEL_FIXED range in " + path +
                    "; using fallback -120..30 dBm");
    }
    return result;
}

float gain_to_dbm(double value,
                  const std::string& type,
                  const level_range& range,
                  int channel_index)
{
    if (type == "power_dbm") {
        return static_cast<float>(value);
    }

    const double normalized = std::max(0.0, std::min(1.0, value));
    const double dbm = range.minimum + normalized * (range.maximum - range.minimum);
    log_info("Channel " + std::to_string(channel_index) +
             " normalized gain=" + std::to_string(normalized) +
             " mapped to output level=" + std::to_string(dbm) + " dBm");
    return static_cast<float>(dbm);
}

bool set_runtime_output_enabled(const options& startup,
                                const std::vector<channel*>& selected_channels,
                                bool enabled)
{
    const state output_state = enabled ? STATE_ON : STATE_OFF;
    for (int logical_channel = 0; logical_channel < startup.num_channels;
         ++logical_channel) {
        channel* selected =
            selected_channels[static_cast<std::size_t>(logical_channel)];
        const int status = tx_config_output(selected, output_state, output_state);
        if (!status_ok(status,
                       enabled ? "runtime tx_config_output(ON, ON)"
                               : "runtime tx_config_output(OFF, OFF)")) {
            return false;
        }
    }
    return true;
}

bool restart_runtime_channels(const options& startup,
                              const std::vector<channel*>& selected_channels)
{
    for (int logical_channel = 0; logical_channel < startup.num_channels;
         ++logical_channel) {
        channel* selected =
            selected_channels[static_cast<std::size_t>(logical_channel)];
        const int status = channel_start(selected);
        if (!status_ok(status, "runtime channel_start")) {
            return false;
        }
    }

    if (startup.trigger_source == "bus") {
        for (int logical_channel = 0; logical_channel < startup.num_channels;
             ++logical_channel) {
            channel* selected =
                selected_channels[static_cast<std::size_t>(logical_channel)];
            const int status = channel_trigger_bus(selected);
            if (!status_ok(status, "runtime channel_trigger_bus")) {
                return false;
            }
        }
    }

    return true;
}

bool apply_runtime_configuration(const options& startup,
                                 const runtime_configuration& previous,
                                 const runtime_configuration& requested,
                                 const level_range& output_range,
                                 const std::vector<channel*>& selected_channels)
{
    (void)previous;

    /*
     * Match the vendor application's streaming reconfiguration lifecycle.
     * Its configuration() path reapplies FFM and TX_REALTIME stream settings
     * on every profile change, then arms output, calls channel_start(), and
     * fires the bus trigger.  Do the same here even when only frequency or
     * output level changed; channel_start() refreshes the latest H2 settings.
     */
    for (int logical_channel = 0; logical_channel < startup.num_channels;
         ++logical_channel) {
        const std::size_t index = static_cast<std::size_t>(logical_channel);
        channel* selected = selected_channels[index];

        const float level_dbm = gain_to_dbm(requested.gain_values[index],
                                            startup.gain_types[index],
                                            output_range,
                                            logical_channel);

        int status = tx_config_ffm(selected,
                                   requested.center_frequencies[index],
                                   level_dbm);
        if (!status_ok(status, "runtime tx_config_ffm")) {
            return false;
        }

        /*
         * Reapply the real-time stream configuration on every runtime update,
         * not only when the sample rate changes.  This mirrors the vendor
         * StreamMode configuration path and avoids re-arming a channel with a
         * stale stream configuration after an RF-only update.
         */
        status = tx_config_stream(selected, requested.sample_rate);
        if (!status_ok(status, "runtime tx_config_stream")) {
            return false;
        }
    }

    if (!set_runtime_output_enabled(startup, selected_channels, true)) {
        return false;
    }
    if (!restart_runtime_channels(startup, selected_channels)) {
        return false;
    }

    return true;
}

bool is_device_not_found_status(int status)
{
    return status == STATUS_ERROR_BUSOPENFAILED ||
           status == STATUS_ERROR_DISCONNECT;
}

std::string device_not_found_message(const options& config, int status)
{
    if (config.physical_interface == "eth") {
        return "H2 ETH device not found or unreachable: ip_address=" +
               config.ip_address + ", status=" + std::to_string(status);
    }

    return "H2 USB device not found or unavailable: device_number=" +
           std::to_string(config.device_number) + ", status=" +
           std::to_string(status);
}

int open_device_with_retry(const options& config,
                           void** device,
                           channel channels[MAXCHANNELS],
                           uint16_t* channel_count,
                           device_info* info)
{
    if (device == nullptr || channel_count == nullptr || info == nullptr) {
        return -1003;
    }

    if (config.physical_interface == "usb") {
        wait_for_usb_cooldown(config.device_number);
        if (g_stop_requested.load()) {
            return STATUS_ERROR_DISCONNECT;
        }
    }

    int status = STATUS_ERROR_DISCONNECT;

    /*
     * H2 USB can need a short recovery interval immediately after a previous
     * stream has been stopped and the device has been closed.  Keep retries
     * inside one worker process so the user does not have to start GRC twice.
     */
    constexpr int max_attempts = 10;
    constexpr int normal_retry_delay_ms = 300;
    constexpr int disconnect_retry_delay_ms = 500;

    eth_setting eth{};
    if (config.physical_interface == "eth") {
        eth.eth_interface = ETH_STANDARD;
        eth.eth_is_ipv6 = 0;
        if (::inet_pton(AF_INET,
                        config.ip_address.c_str(),
                        eth.eth_ip_address) != 1) {
            return -1002;
        }
        eth.eth_remote_port = 5000;
        eth.eth_read_timeout = 5000;
        log_info("Opening H2 via ETH: ip=" + config.ip_address +
                 ", port=5000, timeout_ms=5000");
    } else {
        log_info("Opening H2 via USB: device_number=" +
                 std::to_string(config.device_number));
    }

    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        /*
         * Never blindly overwrite a handle returned by a failed open.
         * A vendor API is allowed to create a partial handle before returning
         * an error.  If that happens, close it before the next attempt.
         */
        if (*device != nullptr) {
            log_warning("A stale/partial H2 handle was present before open retry; "
                        "closing it first");
            const int cleanup_status = device_close(device);
            if (cleanup_status != STATUS_NOERROR) {
                log_warning("device_close(partial handle) returned status=" +
                            std::to_string(cleanup_status));
            }
            *device = nullptr;
        }

        *channel_count = 0;
        std::memset(channels, 0, sizeof(channel) * MAXCHANNELS);
        *info = device_info{};

        const std::string operation =
            config.physical_interface == "eth" ? "device_open_eth" :
                                                  "device_open_usb";

        if (config.physical_interface == "eth") {
            status = device_open_eth(device, eth, channels, channel_count, info);
        } else {
            status = device_open_usb(device,
                                     static_cast<uint8_t>(config.device_number),
                                     channels,
                                     channel_count,
                                     info);
        }

        if (status == STATUS_NOERROR) {
            log_info(operation + " status=" + std::to_string(status));
            if (config.physical_interface == "usb") {
                clear_usb_cooldown(config.device_number);
            }
            return status;
        }

        log_warning(operation + " status=" + std::to_string(status) +
                    " (attempt " + std::to_string(attempt) + "/" +
                    std::to_string(max_attempts) + ")");

        /*
         * Keep the historical retry behavior for all open failures, including
         * STATUS_ERROR_BUSOPENFAILED (-1).  The H2 USB API can transiently
         * return -1/-8 during device recovery even when the USB device is
         * already enumerated by the operating system.  Only report the device
         * as unavailable after all configured open attempts have failed.
         */
        /*
         * Important: if a failed open returned a non-null partial handle, do
         * not lose it by simply assigning nullptr on the next loop.  Release
         * it now.  This is especially relevant to STATUS_ERROR_DISCONNECT.
         */
        if (*device != nullptr) {
            log_warning(operation +
                        " returned a non-null handle on failure; "
                        "closing the partial handle before retry");
            const int cleanup_status = device_close(device);
            if (cleanup_status != STATUS_NOERROR) {
                log_warning("device_close(partial handle) returned status=" +
                            std::to_string(cleanup_status));
            }
            *device = nullptr;
        }

        if (attempt < max_attempts) {
            const int delay_ms =
                status == STATUS_ERROR_DISCONNECT
                    ? disconnect_retry_delay_ms
                    : normal_retry_delay_ms;
            log_info("Waiting " + std::to_string(delay_ms) +
                     " ms before the next H2 open attempt");
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
    }

    return status;
}

int configure_clock(const options& config, void** device)
{
    const double effective_frequency =
        config.clock_source == "internal" ? 100e6 : config.clock_frequency;

    if (config.clock_source == "internal" &&
        std::fabs(config.clock_frequency - 100e6) > 0.5) {
        log_warning("Internal clock frequency is fixed at 100 MHz by the H2 API; "
                    "the requested value is ignored");
    }

    const int status = device_config_clock(device,
                                           to_clock_source(config.clock_source),
                                           effective_frequency,
                                           STATE_OFF);
    if (status == STATUS_ERROR_OPTIONS_MISSING &&
        config.clock_source == "internal") {
        log_warning("Clock configuration option is unavailable; retaining the "
                    "device's internal default clock");
        return STATUS_NOERROR;
    }
    if (!status_ok(status, "device_config_clock")) {
        return status;
    }

    log_info("Clock configured: source=" + config.clock_source +
             ", frequency=" + std::to_string(effective_frequency) + " Hz");
    return STATUS_NOERROR;
}

int configure_gnss(const options& config, void** device)
{
    gnss_setting gnss{};
    int query_status = device_query_gnss(device, &gnss);
    if (query_status == STATUS_ERROR_OPTIONS_MISSING) {
        if (config.trigger_source == "xpps") {
            log_error("XPPS trigger requested, but the GNSS option is unavailable");
            return query_status;
        }
        log_warning("GNSS option is unavailable; GNSS antenna selection is skipped");
        return STATUS_NOERROR;
    }
    if (query_status < 0) {
        log_warning("device_query_gnss failed, status=" +
                    std::to_string(query_status) +
                    "; applying a minimal GNSS configuration");
        gnss = gnss_setting{};
    }

    gnss.antenna = config.gnss_antenna == "external" ? 1 : 0;
    if (config.trigger_source == "xpps") {
        gnss.pps_en = 1;
        gnss.pps_x = 1.0f;
        gnss.pps_delay = 0.0f;
    }

    const int status = device_config_gnss(device, gnss);
    if (status == STATUS_ERROR_OPTIONS_MISSING &&
        config.trigger_source != "xpps") {
        log_warning("GNSS option is unavailable; GNSS antenna selection is skipped");
        return STATUS_NOERROR;
    }
    if (!status_ok(status, "device_config_gnss")) {
        return status;
    }

    log_info("GNSS configured: antenna=" + config.gnss_antenna +
             (config.trigger_source == "xpps" ? ", PPS enabled" : ""));
    return STATUS_NOERROR;
}

int configure_hardware(const options& config,
                       const std::string& cal_directory,
                       void** device,
                       channel channels[MAXCHANNELS],
                       uint16_t* channel_count,
                       device_info* info,
                       std::vector<channel*>* selected_channels)
{
    int status = open_device_with_retry(
        config, device, channels, channel_count, info);
    if (status != STATUS_NOERROR) {
        if (!is_device_not_found_status(status)) {
            log_error("Device open failed after retries, status=" +
                      std::to_string(status));
        }
        return status;
    }

    if (config.first_channel_index + config.num_channels >
        static_cast<int>(*channel_count)) {
        log_error("Device returned " + std::to_string(*channel_count) +
                  " channel(s), but " + std::to_string(config.num_channels) +
                  " channel(s) starting at index " +
                  std::to_string(config.first_channel_index) + " were requested");
        return -1001;
    }

    selected_channels->clear();
    for (int index = 0; index < config.num_channels; ++index) {
        selected_channels->push_back(
            &channels[config.first_channel_index + index]);
    }

    log_info("H2 device opened: model=" + std::to_string(info->model) +
             ", returned_channels=" + std::to_string(*channel_count) +
             ", enabled_channels=" + std::to_string(config.num_channels));

    status = configure_clock(config, device);
    if (status != STATUS_NOERROR) {
        return status;
    }

    status = configure_gnss(config, device);
    if (status != STATUS_NOERROR) {
        return status;
    }

    const level_range output_range = read_level_range(cal_directory, info->model);
    log_info("Output level range used for normalized gain: " +
             std::to_string(output_range.minimum) + ".." +
             std::to_string(output_range.maximum) + " dBm" +
             (output_range.from_file ? " (CalFile)" : " (fallback)"));

    tx_trigger trigger{};
    trigger.source = to_trigger_source(config.trigger_source);
    trigger.action = to_trigger_action(config.trigger_action);
    trigger.edge = to_trigger_edge(config.trigger_edge);
    trigger.count = -1;

    trigger_out output_trigger{};
    output_trigger.enable = config.trigger_out_enable ? STATE_ON : STATE_OFF;
    output_trigger.action = to_trigger_action(config.trigger_out_action);
    output_trigger.edge = to_trigger_edge(config.trigger_out_edge);

    for (int logical_channel = 0; logical_channel < config.num_channels;
         ++logical_channel) {
        channel* selected =
            (*selected_channels)[static_cast<std::size_t>(logical_channel)];
        const std::size_t parameter_index =
            static_cast<std::size_t>(logical_channel);

        log_info("Configuring logical channel " +
                 std::to_string(logical_channel) + ": returned_index=" +
                 std::to_string(config.first_channel_index + logical_channel) +
                 ", channel_num=" + std::to_string(selected->num) +
                 ", channel_type=" +
                 std::to_string(static_cast<int>(selected->type)));

        status = channel_config_lo_mode(selected, to_lo_mode(config.lo_mode));
        if (status == STATUS_ERROR_OPTIONS_MISSING && config.lo_mode == "auto") {
            log_warning("LO mode configuration unavailable on channel " +
                        std::to_string(logical_channel) +
                        "; retaining automatic/default mode");
        } else if (!status_ok(status, "channel_config_lo_mode")) {
            return status;
        }

        /* The requested framework currently exposes only the standard TX port. */
        status = channel_config_port(selected, 0);
        if (status == STATUS_ERROR_OPTIONS_MISSING) {
            log_warning("Port selection unavailable on channel " +
                        std::to_string(logical_channel) +
                        "; retaining the standard TX output");
        } else if (!status_ok(status, "channel_config_port")) {
            return status;
        }

        const float level_dbm = gain_to_dbm(config.gain_values[parameter_index],
                                             config.gain_types[parameter_index],
                                             output_range,
                                             logical_channel);
        status = tx_config_ffm(selected,
                               config.center_frequencies[parameter_index],
                               level_dbm);
        if (!status_ok(status, "tx_config_ffm")) {
            return status;
        }

        status = channel_config_trigger(selected, &trigger);
        if (!status_ok(status, "channel_config_trigger")) {
            return status;
        }

        status = channel_config_trigger_out(selected, &output_trigger);
        if (status == STATUS_ERROR_OPTIONS_MISSING &&
            !config.trigger_out_enable) {
            log_warning("Trigger output option unavailable; disabled state retained");
        } else if (!status_ok(status, "channel_config_trigger_out")) {
            return status;
        }

        status = tx_config_stream(selected, config.sample_rate);
        if (!status_ok(status, "tx_config_stream")) {
            return status;
        }

        status = tx_config_output(selected, STATE_ON, STATE_ON);
        if (!status_ok(status, "tx_config_output")) {
            return status;
        }

        log_info("Channel " + std::to_string(logical_channel) +
                 " RF configured: center_frequency=" +
                 std::to_string(config.center_frequencies[parameter_index]) +
                 " Hz, output_level=" + std::to_string(level_dbm) +
                 " dBm, gain_type=" + config.gain_types[parameter_index] +
                 ", port=TX");
    }

    for (int logical_channel = 0; logical_channel < config.num_channels;
         ++logical_channel) {
        status = channel_start(
            (*selected_channels)[static_cast<std::size_t>(logical_channel)]);
        if (!status_ok(status, "channel_start")) {
            return status;
        }
    }

    if (config.trigger_source == "bus") {
        for (int logical_channel = 0; logical_channel < config.num_channels;
             ++logical_channel) {
            status = channel_trigger_bus(
                (*selected_channels)[static_cast<std::size_t>(logical_channel)]);
            if (!status_ok(status, "channel_trigger_bus")) {
                return status;
            }
        }
        log_info("Bus trigger issued for all enabled channels");
    } else {
        log_info("Channels started and waiting for " + config.trigger_source +
                 " trigger");
    }

    log_info("H2 TX configured: interface=" + config.physical_interface +
             ", channels=" + std::to_string(config.num_channels) +
             ", sample_rate=" + std::to_string(config.sample_rate) +
             " Hz, LO_mode=" + config.lo_mode);
    return STATUS_NOERROR;
}

} // namespace

int main(int argc, char** argv)
{
    options config;
    try {
        config = parse_arguments(argc, argv);
    } catch (const std::exception& error) {
        log_error(error.what());
        return 2;
    }

    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_handler = signal_handler;
    ::sigemptyset(&action.sa_mask);
    ::sigaction(SIGINT, &action, nullptr);
    ::sigaction(SIGTERM, &action, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    const std::string cal_directory = executable_directory() + "/CalFile";
    if (!validate_calfile_directory(cal_directory)) {
        send_status(config.status_fd,
                    "ERROR required CalFile/132.ini not found at " + cal_directory);
        log_error("Required CalFile/132.ini not found at " + cal_directory);
        ::close(config.status_fd);
        ::close(config.control_fd);
        ::close(config.data_fd);
        return 3;
    }

    void* device = nullptr;
    device_info info{};
    channel channels[MAXCHANNELS]{};
    uint16_t channel_count = 0;
    std::vector<channel*> selected_channels;

    const int configure_status = configure_hardware(config,
                                                     cal_directory,
                                                     &device,
                                                     channels,
                                                     &channel_count,
                                                     &info,
                                                     &selected_channels);
    if (configure_status != STATUS_NOERROR) {
        if (is_device_not_found_status(configure_status)) {
            const std::string message =
                device_not_found_message(config, configure_status);
            send_status(config.status_fd, "ERROR " + message);
            log_error(message);
        } else if (configure_status == -1002) {
            const std::string message =
                "Invalid H2 ETH IP address: " + config.ip_address;
            send_status(config.status_fd, "ERROR " + message);
            log_error(message);
        } else {
            send_status(config.status_fd,
                        "ERROR hardware configuration failed, status=" +
                            std::to_string(configure_status));
            log_error("Hardware configuration failed, status=" +
                      std::to_string(configure_status));
        }
        if (device != nullptr) {
            log_warning("Configuration failed after device open; running explicit H2 shutdown");
            (void)shutdown_h2_device(&device,
                                      selected_channels,
                                      config.physical_interface == "usb",
                                      config.device_number);
        }
        ::close(config.status_fd);
        ::close(config.control_fd);
        ::close(config.data_fd);
        return 4;
    }

    const std::size_t startup_aggregate_int16_count =
        aggregate_int16_count(config.points, config.num_channels);

    /*
     * Allocate a bounded four-frame pool using the startup sample-rate-derived
     * geometry. Free buffers are resized exactly when a later generation uses
     * a different point count, so low-rate operation no longer permanently
     * carries four 2M-point allocations.
     */
    std::vector<std::vector<int16_t>> frame_buffers;
    try {
        frame_buffers.reserve(H2_TX_FRAME_QUEUE_DEPTH);
        for (std::size_t index = 0; index < H2_TX_FRAME_QUEUE_DEPTH; ++index) {
            frame_buffers.emplace_back(startup_aggregate_int16_count);
        }
    } catch (const std::exception& error) {
        const std::string message =
            "Unable to allocate H2 TX frame queue: " + std::string(error.what());
        send_status(config.status_fd, "ERROR " + message);
        log_error(message);
        (void)shutdown_h2_device(&device,
                                  selected_channels,
                                  config.physical_interface == "usb",
                                  config.device_number);
        ::close(config.status_fd);
        ::close(config.control_fd);
        ::close(config.data_fd);
        return 7;
    }

    std::vector<std::uint64_t> frame_generations(
        H2_TX_FRAME_QUEUE_DEPTH, config.initial_generation);
    std::vector<std::size_t> frame_points(
        H2_TX_FRAME_QUEUE_DEPTH, config.points);
    std::deque<std::size_t> free_buffers;
    std::deque<std::size_t> ready_buffers;
    for (std::size_t index = 0; index < H2_TX_FRAME_QUEUE_DEPTH; ++index) {
        free_buffers.push_back(index);
    }

    std::mutex frame_mutex;
    std::mutex runtime_mutex;
    std::mutex api_mutex;
    std::condition_variable frame_ready;
    std::condition_variable frame_free;
    std::condition_variable runtime_changed;

    std::atomic<bool> reader_done{ false };
    std::atomic<bool> reader_failed{ false };
    std::atomic<bool> sender_failed{ false };
    std::atomic<bool> supervisor_failed{ false };
    std::atomic<bool> pipeline_stop{ false };
    std::atomic<bool> reconfigure_requested{ false };
    std::atomic<std::uint64_t> requested_generation{ config.initial_generation };
    std::atomic<std::uint64_t> active_generation{ config.initial_generation };
    std::uint64_t frames_sent = 0;

    runtime_configuration active_config;
    active_config.generation = config.initial_generation;
    active_config.sample_rate = config.sample_rate;
    active_config.points = config.points;
    active_config.center_frequencies = config.center_frequencies;
    active_config.gain_values = config.gain_values;
    runtime_configuration pending_config = active_config;

    const level_range runtime_output_range =
        read_level_range(cal_directory, info.model);

    const double frame_time_ms =
        config.sample_rate > 0.0
            ? (static_cast<double>(config.points) / config.sample_rate) * 1000.0
            : 0.0;

    const double startup_prebuffer_ms = frame_time_ms * H2_TX_PREBUFFER_FRAMES;
    const std::size_t startup_prebuffer_bytes =
        aggregate_int16_count(config.points, config.num_channels) * sizeof(int16_t) *
        H2_TX_PREBUFFER_FRAMES;

    log_info("H2 TX buffering: points_per_channel=" +
             std::to_string(config.points) +
             ", frame_time_ms=" + std::to_string(frame_time_ms) +
             ", queue_depth=" + std::to_string(H2_TX_FRAME_QUEUE_DEPTH) +
             ", prebuffer_frames=" + std::to_string(H2_TX_PREBUFFER_FRAMES) +
             ", startup_prebuffer_ms=" + std::to_string(startup_prebuffer_ms) +
             ", startup_prebuffer_bytes=" +
             std::to_string(startup_prebuffer_bytes));

    log_info("Runtime supervisor enabled: center frequency, output level and "
             "sample rate can be updated without restarting the worker");

    send_status(config.status_fd, "READY");
    ::close(config.status_fd);
    config.status_fd = -1;

    auto release_buffer = [&](std::size_t buffer_index) {
        {
            std::lock_guard<std::mutex> lock(frame_mutex);
            free_buffers.push_back(buffer_index);
        }
        frame_free.notify_one();
    };

    auto drop_ready_older_than = [&](std::uint64_t generation) {
        std::size_t dropped = 0;
        std::deque<std::size_t> retained;
        {
            std::lock_guard<std::mutex> lock(frame_mutex);
            while (!ready_buffers.empty()) {
                const std::size_t index = ready_buffers.front();
                ready_buffers.pop_front();
                if (frame_generations[index] < generation) {
                    free_buffers.push_back(index);
                    ++dropped;
                } else {
                    retained.push_back(index);
                }
            }
            ready_buffers.swap(retained);
        }
        if (dropped != 0) {
            log_info("Runtime supervisor discarded " + std::to_string(dropped) +
                     " stale worker IQ frame(s) before generation " +
                     std::to_string(generation));
            frame_free.notify_all();
        }
        frame_ready.notify_all();
    };

    /*
     * Producer thread: receive generation-tagged variable-size frames from GNU
     * Radio. Each frame header contains generation + points, followed by SC16
     * channel-major IQ. A stale frame is still consumed completely so socket
     * framing remains aligned, but it is returned to the free pool instead of
     * reaching tx_send_stream().
     */
    std::thread reader_thread([&]() {
        while (!g_stop_requested.load() && !pipeline_stop.load()) {
            std::size_t buffer_index = 0;

            {
                std::unique_lock<std::mutex> lock(frame_mutex);
                frame_free.wait(lock, [&]() {
                    return g_stop_requested.load() || pipeline_stop.load() ||
                           !free_buffers.empty();
                });

                if (g_stop_requested.load() || pipeline_stop.load()) {
                    break;
                }

                buffer_index = free_buffers.front();
                free_buffers.pop_front();
            }

            std::uint64_t frame_generation = 0;
            std::uint32_t wire_points = 0;

            read_result result = read_exact_block(
                config.data_fd,
                reinterpret_cast<char*>(&frame_generation),
                sizeof(frame_generation));

            if (result == read_result::complete) {
                result = read_exact_block(
                    config.data_fd,
                    reinterpret_cast<char*>(&wire_points),
                    sizeof(wire_points));
                if (result != read_result::complete) {
                    result = read_result::error;
                }
            }

            const std::size_t received_points =
                static_cast<std::size_t>(wire_points);

            if (result == read_result::complete && !valid_tx_points(received_points)) {
                log_error("Invalid IQ frame point count received from GNU Radio: " +
                          std::to_string(received_points));
                result = read_result::error;
            }

            if (result == read_result::complete) {
                const std::size_t frame_int16_count =
                    aggregate_int16_count(received_points, config.num_channels);
                resize_int16_buffer_exact(
                    &frame_buffers[buffer_index], frame_int16_count);
                frame_points[buffer_index] = received_points;

                result = read_exact_block(
                    config.data_fd,
                    reinterpret_cast<char*>(frame_buffers[buffer_index].data()),
                    frame_int16_count * sizeof(int16_t));
            }

            if (result == read_result::complete) {
                frame_generations[buffer_index] = frame_generation;
                const std::uint64_t newest_requested = requested_generation.load();

                if (frame_generation < newest_requested) {
                    release_buffer(buffer_index);
                    continue;
                }

                {
                    std::lock_guard<std::mutex> lock(frame_mutex);
                    ready_buffers.push_back(buffer_index);
                }
                frame_ready.notify_all();
                continue;
            }

            release_buffer(buffer_index);

            if (result == read_result::error && !pipeline_stop.load() &&
                !g_stop_requested.load()) {
                log_error("IQ stream socket closed with a partial, invalid, or "
                          "mismatched variable-size transfer; the incomplete frame "
                          "is discarded");
                reader_failed.store(true);
            }

            break;
        }

        reader_done.store(true);
        frame_ready.notify_all();
        frame_free.notify_all();
        runtime_changed.notify_all();
    });

    /*
     * Control listener: this is the worker-side supervision input. It coalesces
     * rapid GUI changes into the newest pending generation and immediately marks
     * the sender as paused between tx_send_stream() calls.
     */
    std::thread control_thread([&]() {
        log_info("Runtime control listener started");
        while (!g_stop_requested.load() && !pipeline_stop.load()) {
            std::string line;
            const line_read_result result = read_control_line(config.control_fd, &line);
            if (result == line_read_result::complete) {
                runtime_configuration parsed;
                std::string error;
                if (!parse_runtime_configuration(line, config, &parsed, &error)) {
                    log_warning("Ignoring invalid runtime control message: " + error);
                    continue;
                }

                if (parsed.generation <= requested_generation.load()) {
                    continue;
                }

                {
                    std::lock_guard<std::mutex> lock(runtime_mutex);
                    pending_config = parsed;
                    requested_generation.store(parsed.generation);
                    reconfigure_requested.store(true);
                }

                drop_ready_older_than(parsed.generation);

                log_info("Runtime CONFIG received: generation=" +
                         std::to_string(parsed.generation) +
                         ", sample_rate=" + std::to_string(parsed.sample_rate) +
                         " Hz, points_per_frame=" + std::to_string(parsed.points) +
                         ", center_frequency=" +
                         std::to_string(parsed.center_frequencies.front()) +
                         " Hz, gain_value=" +
                         std::to_string(parsed.gain_values.front()));

                runtime_changed.notify_all();
                frame_ready.notify_all();
                continue;
            }

            if (result == line_read_result::error && !pipeline_stop.load() &&
                !g_stop_requested.load()) {
                log_warning("Runtime control socket ended with an invalid partial message");
            }
            break;
        }
        runtime_changed.notify_all();
        frame_ready.notify_all();
    });

    /*
     * Supervisor thread: mirror the vendor streaming application's profile
     * change behavior.  A GUI update pauses the sender between complete
     * tx_send_stream() calls and clears stale queued IQ.  The supervisor then
     * reapplies the latest device/stream configuration immediately; it does
     * not blank RF first and it does not wait for a fresh-frame prebuffer.
     *
     * QT GUI Range can generate many updates while a slider is moving.  A
     * short debounce window coalesces those updates so the H2 API sees the
     * newest value instead of a burst of channel_start()/trigger operations.
     */
    std::thread supervisor_thread([&]() {
        log_info("Runtime supervisor thread started");

        while (!g_stop_requested.load() && !pipeline_stop.load()) {
            runtime_configuration target;
            runtime_configuration previous;

            {
                std::unique_lock<std::mutex> lock(runtime_mutex);
                runtime_changed.wait(lock, [&]() {
                    return g_stop_requested.load() || pipeline_stop.load() ||
                           pending_config.generation > active_config.generation;
                });

                if (g_stop_requested.load() || pipeline_stop.load()) {
                    break;
                }

                /*
                 * Debounce rapid QT GUI Range updates.  If a newer generation
                 * arrives during the quiet window, restart the window and keep
                 * only the newest requested configuration.
                 */
                for (;;) {
                    const std::uint64_t observed_generation =
                        pending_config.generation;
                    runtime_changed.wait_for(
                        lock,
                        std::chrono::milliseconds(H2_TX_RUNTIME_DEBOUNCE_MS),
                        [&]() {
                            return g_stop_requested.load() || pipeline_stop.load() ||
                                   pending_config.generation > observed_generation;
                        });

                    if (g_stop_requested.load() || pipeline_stop.load()) {
                        break;
                    }
                    if (pending_config.generation == observed_generation) {
                        break;
                    }
                }

                if (g_stop_requested.load() || pipeline_stop.load()) {
                    break;
                }

                target = pending_config;
                previous = active_config;
            }

            bool apply_ok = true;
            {
                /*
                 * tx_send_stream() and all reconfiguration API calls share the
                 * same lock.  Therefore the current complete stream transfer
                 * finishes first, then configuration is applied atomically
                 * before another transfer can begin.
                 */
                std::lock_guard<std::mutex> api_lock(api_mutex);

                if (requested_generation.load() > target.generation) {
                    continue;
                }

                log_info("Runtime supervisor applying generation=" +
                         std::to_string(target.generation));

                apply_ok = apply_runtime_configuration(config,
                                                       previous,
                                                       target,
                                                       runtime_output_range,
                                                       selected_channels);
            }

            if (!apply_ok) {
                log_error("Runtime supervisor failed to apply generation=" +
                          std::to_string(target.generation));
                supervisor_failed.store(true);
                pipeline_stop.store(true);
                ::shutdown(config.data_fd, SHUT_RDWR);
                ::shutdown(config.control_fd, SHUT_RDWR);
                frame_ready.notify_all();
                frame_free.notify_all();
                runtime_changed.notify_all();
                break;
            }

            {
                std::lock_guard<std::mutex> lock(runtime_mutex);
                active_config = target;
                active_generation.store(target.generation);
                if (pending_config.generation == target.generation) {
                    reconfigure_requested.store(false);
                }
            }

            drop_ready_older_than(target.generation);

            const double runtime_frame_ms =
                (static_cast<double>(target.points) / target.sample_rate) * 1000.0;
            log_info("Runtime configuration applied: generation=" +
                     std::to_string(target.generation) +
                     ", sample_rate=" + std::to_string(target.sample_rate) +
                     " Hz, points_per_frame=" + std::to_string(target.points) +
                     ", center_frequency=" +
                     std::to_string(target.center_frequencies.front()) +
                     " Hz, gain_value=" +
                     std::to_string(target.gain_values.front()) +
                     ", frame_time_ms=" + std::to_string(runtime_frame_ms));
            log_info("Runtime channel restart completed; IQ streaming resumed");

            runtime_changed.notify_all();
            frame_ready.notify_all();
        }
    });

    /*
     * Consumer thread: feed only frames whose generation exactly matches the
     * currently applied device configuration. At most the tx_send_stream() call
     * already in progress can finish after a new request arrives.
     */
    std::thread sender_thread([&]() {
        {
            std::unique_lock<std::mutex> lock(frame_mutex);
            frame_ready.wait(lock, [&]() {
                return g_stop_requested.load() || pipeline_stop.load() ||
                       reader_done.load() ||
                       ready_buffers.size() >= H2_TX_PREBUFFER_FRAMES;
            });

            if (!g_stop_requested.load() && !pipeline_stop.load() &&
                ready_buffers.size() >= H2_TX_PREBUFFER_FRAMES) {
                log_info("H2 TX prebuffer ready: " +
                         std::to_string(ready_buffers.size()) + " frame(s)");
            }
        }

        while (!g_stop_requested.load() && !pipeline_stop.load()) {
            if (reconfigure_requested.load()) {
                std::unique_lock<std::mutex> lock(runtime_mutex);
                runtime_changed.wait(lock, [&]() {
                    return g_stop_requested.load() || pipeline_stop.load() ||
                           !reconfigure_requested.load();
                });
                continue;
            }

            std::size_t buffer_index = 0;
            std::uint64_t frame_generation = 0;
            std::size_t current_frame_points = 0;

            {
                std::unique_lock<std::mutex> lock(frame_mutex);
                frame_ready.wait(lock, [&]() {
                    return g_stop_requested.load() || pipeline_stop.load() ||
                           reader_done.load() || !ready_buffers.empty() ||
                           reconfigure_requested.load();
                });

                if (g_stop_requested.load() || pipeline_stop.load()) {
                    break;
                }
                if (reconfigure_requested.load()) {
                    continue;
                }
                if (ready_buffers.empty()) {
                    if (reader_done.load()) {
                        break;
                    }
                    continue;
                }

                buffer_index = ready_buffers.front();
                ready_buffers.pop_front();
                frame_generation = frame_generations[buffer_index];
                current_frame_points = frame_points[buffer_index];
            }

            const std::uint64_t applied_generation = active_generation.load();
            if (frame_generation < applied_generation) {
                release_buffer(buffer_index);
                continue;
            }
            if (frame_generation > applied_generation) {
                {
                    std::lock_guard<std::mutex> lock(frame_mutex);
                    ready_buffers.push_front(buffer_index);
                }
                frame_ready.notify_all();
                std::unique_lock<std::mutex> lock(runtime_mutex);
                runtime_changed.wait_for(lock, std::chrono::milliseconds(10));
                continue;
            }

            std::size_t expected_frame_points = 0;
            {
                std::lock_guard<std::mutex> lock(runtime_mutex);
                expected_frame_points = active_config.points;
            }
            if (current_frame_points != expected_frame_points) {
                log_error("IQ frame geometry mismatch for generation " +
                          std::to_string(frame_generation) + ": expected " +
                          std::to_string(expected_frame_points) + " points, received " +
                          std::to_string(current_frame_points));
                release_buffer(buffer_index);
                sender_failed.store(true);
                pipeline_stop.store(true);
                ::shutdown(config.data_fd, SHUT_RDWR);
                ::shutdown(config.control_fd, SHUT_RDWR);
                frame_ready.notify_all();
                frame_free.notify_all();
                runtime_changed.notify_all();
                break;
            }

            bool frame_failed = false;
            bool frame_deferred = false;
            {
                std::lock_guard<std::mutex> api_lock(api_mutex);

                if (reconfigure_requested.load() ||
                    frame_generation != active_generation.load()) {
                    frame_deferred = true;
                } else {
                    for (int logical_channel = 0;
                         logical_channel < config.num_channels;
                         ++logical_channel) {
                        const std::size_t channel_int16_count =
                            current_frame_points * 2U;
                        int16_t* channel_data =
                            frame_buffers[buffer_index].data() +
                            static_cast<std::size_t>(logical_channel) *
                                channel_int16_count;

                        const int status = tx_send_stream(
                            selected_channels[static_cast<std::size_t>(logical_channel)],
                            channel_data,
                            static_cast<uint32_t>(current_frame_points));

                        if (status < 0) {
                            log_error("tx_send_stream failed on channel " +
                                      std::to_string(logical_channel) +
                                      ", status=" + std::to_string(status));
                            frame_failed = true;
                            sender_failed.store(true);
                            break;
                        }
                        if (status > 0) {
                            log_warning("tx_send_stream warning on channel " +
                                        std::to_string(logical_channel) +
                                        ", status=" + std::to_string(status));
                        }
                    }
                }
            }

            if (frame_deferred) {
                const std::uint64_t now_active = active_generation.load();
                if (frame_generation < now_active) {
                    release_buffer(buffer_index);
                } else {
                    std::lock_guard<std::mutex> lock(frame_mutex);
                    ready_buffers.push_front(buffer_index);
                    frame_ready.notify_all();
                }
                continue;
            }

            release_buffer(buffer_index);

            if (frame_failed) {
                pipeline_stop.store(true);
                ::shutdown(config.data_fd, SHUT_RDWR);
                ::shutdown(config.control_fd, SHUT_RDWR);
                frame_ready.notify_all();
                frame_free.notify_all();
                runtime_changed.notify_all();
                break;
            }

            ++frames_sent;
            if (frames_sent == 1) {
                log_info("First buffered multi-channel IQ frame sent successfully: "
                         "points_per_channel=" +
                         std::to_string(current_frame_points) + ", channels=" +
                         std::to_string(config.num_channels) + ", generation=" +
                         std::to_string(frame_generation));
            }
        }
    });

    reader_thread.join();
    frame_ready.notify_all();
    frame_free.notify_all();
    sender_thread.join();

    pipeline_stop.store(true);
    ::shutdown(config.control_fd, SHUT_RDWR);
    runtime_changed.notify_all();
    frame_ready.notify_all();
    frame_free.notify_all();

    control_thread.join();
    supervisor_thread.join();

    ::close(config.control_fd);
    config.control_fd = -1;
    ::close(config.data_fd);
    config.data_fd = -1;

    const bool stream_failed = reader_failed.load() || sender_failed.load() ||
                               supervisor_failed.load();


    const int shutdown_status =
        shutdown_h2_device(&device,
                           selected_channels,
                           config.physical_interface == "usb",
                           config.device_number);

    if (shutdown_status != STATUS_NOERROR) {
        log_warning("H2 shutdown completed with status=" +
                    std::to_string(shutdown_status));
    }

    if (stream_failed) {
        return 6;
    }
    return shutdown_status == STATUS_NOERROR ? 0 : 5;
}
