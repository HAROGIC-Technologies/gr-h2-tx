/* -*- c++ -*- */
/*
 * Copyright 2026 HAROGIC.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef INCLUDED_HTRA_HTRA_SINK_H
#define INCLUDED_HTRA_HTRA_SINK_H

#include <gnuradio/htra/api.h>
#include <gnuradio/sync_block.h>

#include <memory>
#include <string>
#include <vector>

namespace gr {
namespace htra {

/*!
 * \brief HAROGIC H2 multi-channel IQ transmitter sink.
 * \ingroup htra
 *
 * The block accepts one GNU Radio stream input for each enabled H2 channel.
 * Input items may be complex float32 (fc32) or interleaved complex int16
 * vectors (sc16, GNU Radio short with vlen=2).
 */
class HTRA_API htra_sink : virtual public gr::sync_block
{
public:
    typedef std::shared_ptr<htra_sink> sptr;

    /*!
     * \brief Full HTRA: IQ Sink constructor.
     *
     * Real-time stream mode supports sample rates up to 62.5 MS/s. IQ frame
     * size follows sample rate using a 250 ms target window, clamped to
     * 250,000..2,000,000 points per channel. Center frequency, output level
     * and stream sample rate can be changed
     * while the flowgraph is running through the setters below.
     */
    static sptr make(const std::string& physical_interface,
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
                     const std::vector<std::string>& ports);

    /*!
     * \brief Legacy single-channel USB constructor retained for old scripts.
     */
    static sptr make(int device_index,
                     int tx_channel_index,
                     double sample_rate,
                     double center_freq,
                     float level);

    /* Runtime controls used by GRC callbacks / QT GUI Range variables. */
    virtual void set_sample_rate(double sample_rate) = 0;
    virtual void set_center_freq(int channel_index, double center_freq) = 0;
    virtual void set_gain_value(int channel_index, double gain_value) = 0;

    /*!
     * \brief Flush queued IQ and start a new IQ-data generation.
     *
     * Use this when an upstream waveform parameter changes and the application
     * wants already-buffered samples from the previous waveform discarded.
     */
    virtual void refresh_stream() = 0;
};

} // namespace htra
} // namespace gr

#endif /* INCLUDED_HTRA_HTRA_SINK_H */
