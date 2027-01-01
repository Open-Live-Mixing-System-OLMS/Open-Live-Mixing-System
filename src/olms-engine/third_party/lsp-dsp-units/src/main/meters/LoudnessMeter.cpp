/*
 * Copyright (C) 2026 Linux Studio Plugins Project <https://lsp-plug.in/>
 *           (C) 2026 Vladimir Sadovnikov <sadko4u@gmail.com>
 *
 * This file is part of lsp-dsp-units
 * Created on: 20 сент. 2023 г.
 *
 * lsp-dsp-units is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * any later version.
 *
 * lsp-dsp-units is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with lsp-dsp-units. If not, see <https://www.gnu.org/licenses/>.
 */

#include <lsp-plug.in/dsp-units/units.h>
#include <lsp-plug.in/common/alloc.h>
#include <lsp-plug.in/common/bits.h>
#include <lsp-plug.in/common/debug.h>
#include <lsp-plug.in/dsp-units/meters/LoudnessMeter.h>

namespace lsp
{
    namespace dspu
    {
        static constexpr size_t BUFFER_SIZE     = 0x400;
        static constexpr size_t CHUNK_BITS      = 9;
        static constexpr size_t CHUNK_SIZE      = 1 << CHUNK_BITS;
        static constexpr size_t CHUNK_MASK      = CHUNK_SIZE - 1;
        static constexpr size_t MIN_MSQR_RATE   = 0x4000;

        LoudnessMeter::LoudnessMeter()
        {
            construct();
        }

        LoudnessMeter::~LoudnessMeter()
        {
            destroy();
        }

        void LoudnessMeter::construct()
        {
            vChannels           = NULL;
            vBuffer             = NULL;
            vBufs               = NULL;
            vGains              = NULL;

            fPeriod             = 0.0f;
            fMaxPeriod          = 0.0f;
            fAvgCoeff           = 1.0f;
            fLoudness           = 0.0f;

            nPeriod             = 0;
            nMSRefresh          = 0;
            nSampleRate         = 0;
            nChannels           = 0;
            enWeight            = bs::WEIGHT_NONE;
            nFlags              = F_UPD_ALL;
            nDataHead           = 0;
            nDataSize           = 0;

            pData               = NULL;
            pVarData            = NULL;
        }

        void LoudnessMeter::destroy()
        {
            if (pData != NULL)
            {
                for (size_t i=0; i<nChannels; ++i)
                {
                    channel_t * const c     = &vChannels[i];
                    c->sFilter.destroy();
                    c->sBank.destroy();
                }

                free_aligned(pData);
                pData               = NULL;
                vChannels           = NULL;
                vBuffer             = NULL;
                vBufs               = NULL;
                vGains              = NULL;
            }

            if (pVarData != NULL)
            {
                free_aligned(pVarData);
                pVarData            = NULL;
            }
        }

        status_t LoudnessMeter::init(size_t channels, float max_period)
        {
            destroy();

            // Allocate data
            const size_t szof_channels  = align_size(channels * sizeof(channel_t), DEFAULT_ALIGN);
            const size_t szof_buffer    = align_size(sizeof(float) * BUFFER_SIZE, DEFAULT_ALIGN);
            const size_t szof_vbufs     = align_size(sizeof(float *) * channels, DEFAULT_ALIGN);
            const size_t szof_vgains    = align_size(sizeof(float) * channels, DEFAULT_ALIGN);
            const size_t to_alloc       =
                szof_channels +
                szof_buffer +
                szof_vbufs +
                szof_vgains +
                channels * szof_buffer;

            uint8_t *ptr            = alloc_aligned<uint8_t>(pData, to_alloc, DEFAULT_ALIGN);
            if (ptr == NULL)
                return STATUS_NO_MEM;

            // Allocate buffers
            vChannels               = advance_ptr_bytes<channel_t>(ptr, szof_channels);
            vBuffer                 = advance_ptr_bytes<float>(ptr, szof_buffer);

            // Cleanup
            dsp::fill_zero(vBuffer, BUFFER_SIZE);
            for (size_t i=0; i<channels; ++i)
            {
                channel_t * const c     = &vChannels[i];
                c->sBank.construct();
                c->sFilter.construct();

                if (!c->sBank.init(4))
                    return STATUS_NO_MEM;
                if (!c->sFilter.init(&c->sBank))
                    return STATUS_NO_MEM;

                c->vIn                  = NULL;
                c->vOut                 = NULL;
                c->vData                = NULL;
                c->vChunks              = NULL;
                c->vMS                  = advance_ptr_bytes<float>(ptr, szof_buffer);

                c->fMS                  = 0.0f;
                c->fWeight              = 0.0f;
                c->fLink                = 1.0f;
                c->enDesignation        = bs::CHANNEL_NONE;

                c->nFlags               = C_ENABLED;
                c->nOffset              = 0;
            }

            // Set-up default designations
            if (channels == 1)
            {
                channel_t * const c     = &vChannels[0];
                c->enDesignation        = bs::CHANNEL_CENTER;
                c->fWeight              = bs::channel_weighting(c->enDesignation);
            }
            else if (channels == 2)
            {
                channel_t * const l     = &vChannels[0];
                channel_t * const r     = &vChannels[1];

                l->enDesignation        = bs::CHANNEL_LEFT;
                l->fWeight              = bs::channel_weighting(l->enDesignation);
                r->enDesignation        = bs::CHANNEL_RIGHT;
                r->fWeight              = bs::channel_weighting(r->enDesignation);
            }

            // Initialize channels
            for (size_t i=0; i<channels; ++i)
            {
                channel_t * const c     = &vChannels[i];

                if (!c->sFilter.init(&c->sBank))
                    return STATUS_NO_MEM;
            }

            vBufs                   = advance_ptr_bytes<float *>(ptr, szof_vbufs);
            vGains                  = advance_ptr_bytes<float>(ptr, szof_vgains);

            // Initialize settings
            fPeriod                 = lsp_min(max_period, dspu::bs::LUFS_MEASURE_PERIOD_MS);  // BS.1770-5: RMS measurement period
            fMaxPeriod              = max_period;
            fAvgCoeff               = 1.0f;
            fLoudness               = 0.0f;

            nPeriod                 = 0;
            nMSRefresh              = 0;
            nSampleRate             = 0;
            nChannels               = channels;
            enWeight                = bs::WEIGHT_K;
            nFlags                  = F_UPD_ALL;

            nDataHead               = 0;
            nDataSize               = 0;

            return STATUS_OK;
        }

        status_t LoudnessMeter::bind(size_t id, float *out, const float *in, size_t pos)
        {
            if (id >= nChannels)
                return STATUS_OVERFLOW;

            channel_t * const c = &vChannels[id];
            c->vIn              = in;
            c->vOut             = out;
            c->nOffset          = pos;

            return STATUS_OK;
        }

        void LoudnessMeter::set_weighting(bs::weighting_t weighting)
        {
            if (weighting == enWeight)
                return;

            enWeight        = weighting;
            nFlags         |= F_UPD_FILTERS;
        }

        status_t LoudnessMeter::set_designation(size_t id, bs::channel_t designation)
        {
            if (id >= nChannels)
                return STATUS_OVERFLOW;

            channel_t * const c = &vChannels[id];
            c->enDesignation    = designation;
            c->fWeight          = bs::channel_weighting(designation);

            return STATUS_OK;
        }

        bs::channel_t LoudnessMeter::designation(size_t id) const
        {
            return (id < nChannels) ? vChannels[id].enDesignation : bs::CHANNEL_NONE;
        }

        status_t LoudnessMeter::set_link(size_t id, float link)
        {
            if (id >= nChannels)
                return STATUS_OVERFLOW;

            channel_t * const c = &vChannels[id];
            c->fLink            = lsp_limit(link, 0.0f, 1.0f);

            return STATUS_OK;
        }

        float LoudnessMeter::link(size_t id) const
        {
            return (id < nChannels) ? vChannels[id].fLink : 0.0f;
        }

        status_t LoudnessMeter::set_active(size_t id, bool active)
        {
            if (id >= nChannels)
                return STATUS_OVERFLOW;

            channel_t * const c = &vChannels[id];
            if (bool(c->nFlags & C_ENABLED) == active)
                return STATUS_OK;

            c->nFlags           = lsp_setflag(c->nFlags, C_ENABLED, active);

            if (active)
            {
                dsp::fill_zero(c->vData, nDataSize);
                dsp::fill(c->vChunks, -1.0f, nDataSize >> CHUNK_BITS);
                c->fMS             = 0.0f;
            }

            return STATUS_OK;
        }

        bool LoudnessMeter::active(size_t id) const
        {
            return (id < nChannels) ? bool(vChannels[id].nFlags & C_ENABLED) : false;
        }

        void LoudnessMeter::set_period(float period)
        {
            period          = lsp_limit(period, 0.0f, fMaxPeriod);
            if (fPeriod == period)
                return;

            fPeriod         = period;
            nFlags         |= F_UPD_TIME;
        }

        void LoudnessMeter::clear()
        {
            if (vChannels == NULL)
                return;

            fLoudness               = 0.0f;

            for (size_t i=0; i<nChannels; ++i)
            {
                channel_t * const c     = &vChannels[i];

                c->sFilter.clear();
                if (c->nFlags & C_ENABLED)
                {
                    dsp::fill_zero(c->vData, nDataSize);
                    dsp::fill(c->vChunks, -1.0f, nDataSize >> CHUNK_BITS);
                    c->fMS                  = 0.0f;
                }
            }
        }

        status_t LoudnessMeter::set_sample_rate(size_t sample_rate)
        {
            if (nSampleRate == sample_rate)
                return STATUS_OK;

            // Reallocate ring buffers for RMS estimation and lookahead
            const size_t period_samples = lsp_max(size_t(dspu::millis_to_samples(sample_rate, fMaxPeriod)) + BUFFER_SIZE, CHUNK_SIZE);
            const size_t len_period     = round_pow2(fixed_int(period_samples));
            const size_t szof_period    = align_size(len_period * sizeof(float), DEFAULT_ALIGN);
            const size_t szof_chunks    = align_size(szof_period >> CHUNK_BITS, DEFAULT_ALIGN);

            size_t to_alloc         =
                nChannels * (szof_period + szof_chunks);

            uint8_t *buf            = realloc_aligned<uint8_t>(pVarData, to_alloc, DEFAULT_ALIGN);
            if (buf == NULL)
                return STATUS_NO_MEM;

            // Store new pointers to buffers
            for (size_t i=0; i<nChannels; ++i)
            {
                channel_t * const c     = &vChannels[i];
                c->vData                = advance_ptr_bytes<float>(buf, szof_period);
                c->vChunks              = advance_ptr_bytes<float>(buf, szof_chunks);
            }

            // Update settings
            nSampleRate             = sample_rate;
            nDataSize               = uint32_t(len_period);
            nDataHead               = 0;
            nFlags                  = F_UPD_ALL;

            // Clear all buffers
            clear();

            return STATUS_OK;
        }

        size_t LoudnessMeter::latency() const
        {
            return dspu::millis_to_samples(nSampleRate, fPeriod);
        }

        void LoudnessMeter::update_settings()
        {
            if (nFlags == 0)
                return;

            if (nFlags & F_UPD_TIME)
            {
                const size_t old_period     = nPeriod;
                nPeriod                     = uint32_t(lsp_max(dspu::millis_to_samples(nSampleRate, fPeriod), 1.0f));
                fAvgCoeff                   = 1.0f / float(nPeriod);
                nMSRefresh                  = 0;

                // Reset current chunk if caching mode has changed
                if ((old_period >= MIN_MSQR_RATE) != (nPeriod >= MIN_MSQR_RATE))
                {
                    for (size_t i=0; i<nChannels; ++i)
                    {
                        channel_t * const c     = &vChannels[i];
                        if (!(c->nFlags & C_ENABLED))
                            continue;

                        if (c->vChunks != NULL)
                            c->vChunks[nDataHead >> CHUNK_BITS] = -1.0f;
                    }
                }
            }

            if (nFlags & F_UPD_FILTERS)
            {
                dspu::filter_params_t fp;

                fp.nType        = FLT_NONE;
                fp.nSlope       = 0;
                fp.fFreq        = 0.0f;
                fp.fFreq2       = 0.0f;
                fp.fGain        = 1.0f;
                fp.fQuality     = 0.0f;

                for (size_t i=0; i<nChannels; ++i)
                {
                    channel_t * const c     = &vChannels[i];

                    c->sBank.begin();
                    switch (enWeight)
                    {
                        case bs::WEIGHT_A:  fp.nType    = dspu::FLT_A_WEIGHTED; break;
                        case bs::WEIGHT_B:  fp.nType    = dspu::FLT_B_WEIGHTED; break;
                        case bs::WEIGHT_C:  fp.nType    = dspu::FLT_C_WEIGHTED; break;
                        case bs::WEIGHT_D:  fp.nType    = dspu::FLT_D_WEIGHTED; break;
                        case bs::WEIGHT_K:  fp.nType    = dspu::FLT_K_WEIGHTED; break;
                        case bs::WEIGHT_NONE:
                        default:
                            break;
                    }

                    c->sFilter.update(nSampleRate, &fp);
                    c->sFilter.rebuild();
                    c->sBank.end(true);
                }
            }

            // Reset flags
            nFlags      = 0;
        }

        float LoudnessMeter::sum_chunks(float *chunks, const float *data, size_t first, size_t last)
        {
            float ms        = 0.0f;
            for (size_t i=first; i < last; ++i)
            {
                float cv        = chunks[i];
                if (cv < 0.0f)
                {
                    cv              = dsp::h_sqr_sum(&data[i << CHUNK_BITS], CHUNK_SIZE);
                    chunks[i]       = cv;
                }
                ms             += cv;
            }

            return ms;
        }

        void LoudnessMeter::refresh_rms()
        {
            if (nMSRefresh > 0)
                return;

            const size_t period     = nPeriod;
            const size_t head       = nDataHead;
            const size_t tail       = (head + nDataSize - period) & (nDataSize - 1);

            if (period >= MIN_MSQR_RATE)
            {
                const size_t csize      = nDataSize >> CHUNK_BITS;
                const size_t chead      = head >> CHUNK_BITS;
                const size_t ctail      = (tail + CHUNK_MASK) >> CHUNK_BITS;

                // Solid buffers
                for (size_t i=0; i<nChannels; ++i)
                {
                    channel_t * const c     = &vChannels[i];
                    if (!(c->nFlags & C_ENABLED))
                        continue;

                    float * const chunks    = c->vChunks;
                    float * const data      = c->vData;

                    // Compute sum for partial tail chunk
                    float ms                = dsp::h_sqr_sum(&data[tail], (ctail << CHUNK_BITS) - tail);
                    ms                     += dsp::h_sqr_sum(&data[chead << CHUNK_BITS], head - (chead << CHUNK_BITS));

                    // For wrapped buffers we need to split summing operation into two
                    if (tail >= head)
                    {
                        ms                     += sum_chunks(chunks, data, ctail, csize);
                        ms                     += sum_chunks(chunks, data, 0, chead);
                    }
                    else
                        ms                     += sum_chunks(chunks, data, ctail, chead);

                    c->fMS          = ms;
                }
            }
            else
            {
                if (tail < head)
                {
                    // Solid buffers
                    for (size_t i=0; i<nChannels; ++i)
                    {
                        channel_t * const c     = &vChannels[i];
                        if (c->nFlags & C_ENABLED)
                            c->fMS         = dsp::h_sqr_sum(&c->vData[tail], head - tail);
                    }
                }
                else
                {
                    // Wrapped buffers
                    for (size_t i=0; i<nChannels; ++i)
                    {
                        channel_t * const c     = &vChannels[i];
                        if (c->nFlags & C_ENABLED)
                            c->fMS         =
                                dsp::h_sqr_sum(c->vData, head) +
                                dsp::h_sqr_sum(&c->vData[tail], nDataSize - tail);
                    }
                }
            }

            // Reset the counter
            nMSRefresh          = lsp_max(MIN_MSQR_RATE, period >> 2);
        }

        void LoudnessMeter::process_channels(float * out, size_t offset, size_t samples)
        {
            const size_t dsize  = nDataSize;
            const size_t mask   = dsize - 1;
            const size_t period = nPeriod;
            size_t mixed        = 0;        // Number of loudness channels mixed together

            // Pre-process each channel individually
            for (size_t i=0; i<nChannels; ++i)
            {
                channel_t * const c     = &vChannels[i];
                if (!(c->nFlags & C_ENABLED))
                    continue;
                if (c->vIn == NULL)
                    continue;

                // Apply the weighting filter and compute the Mean Square value
                float * const data  = c->vData;
                float * const vms   = c->vMS;
                float * const chunks= c->vChunks;
                size_t head         = nDataHead;
                size_t tail         = (head + dsize - period) & mask;

                for (size_t j=0; j<samples; )
                {
                    const size_t avail      = CHUNK_SIZE - (head & CHUNK_MASK);
                    const size_t to_do      = lsp_min(avail, dsize - tail, samples - j);

                    // Apply weighting filter
                    c->sFilter.process(&data[head], &c->vIn[offset + j], to_do);

                    // Compute the mean square for processed samples and store to the buffer
                    c->fMS = dsp::moving_mean_sqr(
                        &vms[j], &data[tail], &data[head],
                        c->fMS, fAvgCoeff, to_do);

                    // Cache mean square value in chunk or reset chunk to invalid value if period is too small
                    const size_t chunk_id           =  head >> CHUNK_BITS;
                    if (period >= MIN_MSQR_RATE)
                    {
                        if (chunks[chunk_id] < 0.0f)
                        {
                            const size_t chead          = chunk_id << CHUNK_BITS;
                            chunks[chunk_id]            = dsp::h_sqr_sum(&data[chead], to_do + head - chead);
                        }
                        else
                        {
                            const float ms              = dsp::h_sqr_sum(&data[head], to_do);
                            if (avail == CHUNK_SIZE)
                                chunks[chunk_id]            = ms;
                            else
                                chunks[chunk_id]           += ms;
                        }
                    }
                    else
                        chunks[chunk_id]            = -1.0f;

                    // Update pointers
                    head                = (head + to_do) & mask;
                    tail                = (tail + to_do) & mask;
                    j                  += to_do;
                }

                // Add mean square values to the loudness estimation buffer
                vBufs[mixed]        = vms;
                vGains[mixed]       = c->fWeight;
                ++mixed;
            }

            // Mix all gains together and convert to mean squares
            dsp::mix_copyn(out, vBufs, vGains, mixed, samples);
            if (mixed > 0)
                dsp::ssqrt1(out, samples);
        }

        void LoudnessMeter::process(float *out, size_t count)
        {
            update_settings();

            for (size_t offset = 0; offset < count; )
            {
                refresh_rms();

                // Apply data
                float * const dst   = (out != NULL) ? &out[offset] : vBuffer;
                const size_t to_do  = lsp_min(count - offset, nMSRefresh, BUFFER_SIZE);

                process_channels(dst, offset, to_do);

                // Remember last measured loudness
                fLoudness           = dst[to_do - 1];

                // Post-process each channel individually: convert mean squares into
                // RMS and perform the linking
                for (size_t i=0; i<nChannels; ++i)
                {
                    channel_t * const c = &vChannels[i];
                    if (!(c->nFlags & C_ENABLED))
                        continue;

                    if (c->vOut != NULL)
                    {
                        float * const cout = &c->vOut[c->nOffset];
                        if (c->fLink <= 0.0f)
                            dsp::ssqrt2(cout, c->vMS, to_do);
                        else if (c->fLink >= 1.0f)
                            dsp::copy(cout, dst, to_do);
                        else
                        {
                            dsp::ssqrt2(cout, c->vMS, to_do);
                            dsp::mix2(cout, dst, 1.0f - c->fLink, c->fLink, to_do);
                        }
                    }

                    c->nOffset         += to_do;
                }

                // Update pointers
                nDataHead           = (nDataHead + to_do) & (nDataSize - 1);
                nMSRefresh         -= to_do;
                offset             += to_do;
            }
        }

        void LoudnessMeter::process(float *out, size_t count, float gain)
        {
            update_settings();

            for (size_t offset = 0; offset < count; )
            {
                refresh_rms();

                // Apply data
                float * const dst   = (out != NULL) ? &out[offset] : vBuffer;
                const size_t to_do  = lsp_min(count - offset, nMSRefresh, BUFFER_SIZE);

                process_channels(dst, offset, to_do);

                // Remember last measured loudness
                fLoudness           = dst[to_do - 1];

                // Post-process each channel individually: convert mean squares into
                // RMS and perform the linking
                for (size_t i=0; i<nChannels; ++i)
                {
                    channel_t * const c = &vChannels[i];
                    if (!(c->nFlags & C_ENABLED))
                        continue;

                    if (c->vOut != NULL)
                    {
                        float * const cout = &c->vOut[c->nOffset];
                        if (c->fLink <= 0.0f)
                        {
                            dsp::ssqrt2(cout, c->vMS, to_do);
                            dsp::mul_k2(cout, gain, to_do);
                        }
                        else if (c->fLink >= 1.0f)
                            dsp::mul_k3(cout, dst, gain, to_do);
                        else
                        {
                            dsp::ssqrt2(cout, c->vMS, to_do);
                            dsp::mix2(cout, dst, (1.0f - c->fLink) * gain, c->fLink * gain, to_do);
                        }
                    }

                    c->nOffset         += to_do;
                }

                // Update pointers
                nDataHead           = (nDataHead + to_do) & (nDataSize - 1);
                nMSRefresh         -= to_do;
                offset             += to_do;
            }
            
            // Apply post-gain
            if ((out != NULL) && (gain != 1.0f))
            	dsp::mul_k2(out, gain, count);
        }

        void LoudnessMeter::dump(IStateDumper *v) const
        {
            v->begin_array("vChannels", vChannels, nChannels);
            {
                for (size_t i=0; i<nChannels; ++i)
                {
                    channel_t *c    = &vChannels[i];

                    v->begin_object(c, sizeof(channel_t));
                    {
                        v->write_object("sBank", &c->sBank);
                        v->write_object("sFilter", &c->sFilter);

                        v->write("vIn", c->vIn);
                        v->write("vOut", c->vOut);
                        v->write("vData", c->vData);
                        v->write("vChunks", c->vChunks);
                        v->write("vMS", c->vMS);

                        v->write("fMS", c->fMS);
                        v->write("fWeight", c->fWeight);
                        v->write("fLink", c->fLink);
                        v->write("enDesignation", c->enDesignation);

                        v->write("nFlags", c->nFlags);
                        v->write("nOffset", c->nOffset);
                    }
                    v->end_object();
                }
            }
            v->end_array();

            v->write("vBuffer", vBuffer);
            v->write("vBufs", vBufs);
            v->write("vGains", vGains);

            v->write("fPeriod", fPeriod);
            v->write("fMaxPeriod", fMaxPeriod);
            v->write("fAvgCoeff", fAvgCoeff);
            v->write("fLoudness", fLoudness);

            v->write("nSampleRate", nSampleRate);
            v->write("nPeriod", nPeriod);
            v->write("nMSRefresh", nMSRefresh);
            v->write("nChannels", nChannels);
            v->write("nFlags", nFlags);
            v->write("nDataHead", nDataHead);
            v->write("nDataSize", nDataSize);
            v->write("enWeight", enWeight);

            v->write("pData", pData);
            v->write("pVarData", pVarData);
        }

    } /* namespace dspu */
} /* namespace lsp */



