/* -*- c++ -*- */
/*
 * Copyright 2026 HAROGIC.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef INCLUDED_HTRA_HTRA_SINK_IMPL_H
#define INCLUDED_HTRA_HTRA_SINK_IMPL_H

#include <gnuradio/htra/htra_sink.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/types.h>

namespace gr {
namespace htra {

class htra_sink_impl : public htra_sink
{
private:
    /*
     * H2 stream mode is limited to 62.5 MS/s. Transfer points are derived from
     * sample rate so one frame represents about 250 ms at low/mid rates while
     * remaining inside the vendor-validated 250k..2M point range:
     *
     *   points = clamp(sample_rate * 0.25 s, 250000, 2000000)
     *
     * Runtime configuration uses a monotonically increasing generation ID.
     * Every data frame carries both its generation and its point count. When
     * center frequency, output level, sample rate, or refresh_stream() changes
     * the generation, queued old-generation frames are discarded on both sides
     * of the Sink/worker IPC boundary. A sample-rate change also resizes free
     * host buffers to the new frame geometry before fresh IQ is accepted.
     */
    static constexpr double k_max_stream_sample_rate = 62.5e6;
    static constexpr double k_target_frame_seconds = 0.25;
    static constexpr std::size_t k_min_tx_points = 250000;
    static constexpr std::size_t k_max_tx_points = 2000000;
    static constexpr std::size_t k_int16_per_iq = 2;
    static constexpr std::size_t k_buffer_count = 4;
    static constexpr std::size_t k_no_buffer = static_cast<std::size_t>(-1);

    std::string d_physical_interface;
    int d_device_number;
    std::string d_ip_address;
    std::string d_input_type;
    std::string d_gnss_antenna;
    std::string d_clock_source;
    double d_clock_frequency;
    std::string d_trigger_source;
    std::string d_trigger_action;
    std::string d_trigger_edge;
    bool d_trigger_out_enable;
    std::string d_trigger_out_action;
    std::string d_trigger_out_edge;
    int d_first_channel_index;
    int d_num_channels;
    double d_sample_rate;
    std::size_t d_tx_points;
    std::string d_lo_mode;
    std::vector<double> d_center_frequencies;
    std::vector<double> d_gain_values;
    std::vector<std::string> d_gain_types;
    std::vector<std::string> d_ports;

    std::atomic<bool> d_running{ false };
    std::atomic<bool> d_writer_stop{ false };
    std::atomic<bool> d_worker_failed{ false };
    std::atomic<std::uint64_t> d_config_generation{ 1 };

    pid_t d_worker_pid{ -1 };
    int d_data_fd{ -1 };
    int d_control_fd{ -1 };
    int d_status_fd{ -1 };
    std::thread d_writer_thread;

    /*
     * One queued buffer contains one complete transfer for every enabled
     * channel. Point count is fixed within a generation but may change when
     * Sample Rate changes. Layout is channel-major:
     *
     *   ch0: I0 Q0 ... I(N-1) Q(N-1)
     *   ch1: I0 Q0 ... I(N-1) Q(N-1)
     *   ...
     */
    std::vector<std::vector<int16_t>> d_buffers;
    std::vector<std::uint64_t> d_buffer_generations;
    std::vector<std::size_t> d_buffer_points;
    std::deque<std::size_t> d_free_buffers;
    std::deque<std::size_t> d_ready_buffers;
    std::size_t d_current_buffer{ k_no_buffer };
    std::size_t d_current_fill_points{ 0 };

    std::mutex d_lifecycle_mutex;
    std::mutex d_queue_mutex;
    std::mutex d_config_mutex;
    std::mutex d_control_mutex;
    std::condition_variable d_queue_not_empty;
    std::condition_variable d_queue_not_full;

    std::string worker_path() const;
    std::string expected_calfile_directory() const;
    bool validate_calfile_directory(const std::string& directory) const;

    static std::size_t calculate_tx_points(double sample_rate) noexcept;
    std::size_t aggregate_int16_count(std::size_t points) const noexcept;
    void resize_buffer_exact_locked(std::size_t buffer_index, std::size_t points);
    void resize_free_buffers_locked(std::size_t points);
    void reset_buffer_pool_locked();
    void flush_queued_iq_locked(std::uint64_t new_generation);
    bool spawn_worker_locked();
    void stop_worker_locked();
    bool wait_for_worker_ready_locked(int timeout_ms);
    bool wait_for_worker_exit_locked(int timeout_ms);

    void writer_loop();
    bool send_data_bytes(const void* data, std::size_t byte_count);
    bool send_control_line(const std::string& line);
    bool publish_runtime_configuration(std::uint64_t generation,
                                       const std::string& reason);
    void runtime_configuration_changed(const std::string& reason);

    static int16_t float_to_i16(float sample) noexcept;

public:
    htra_sink_impl(const std::string& physical_interface,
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
                   const std::vector<std::string>& ports);

    ~htra_sink_impl() override;

    bool start() override;
    bool stop() override;

    void set_sample_rate(double sample_rate) override;
    void set_center_freq(int channel_index, double center_freq) override;
    void set_gain_value(int channel_index, double gain_value) override;
    void refresh_stream() override;

    int work(int noutput_items,
             gr_vector_const_void_star& input_items,
             gr_vector_void_star& output_items) override;
};

} // namespace htra
} // namespace gr

#endif /* INCLUDED_HTRA_HTRA_SINK_IMPL_H */
