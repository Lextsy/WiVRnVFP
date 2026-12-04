/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include "decoder/decoder.h"
#include "utils/sync_queue.h"
#include "wivrn_packets.h"
#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <thread>
#include <unordered_map>

#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <vulkan/vulkan_raii.hpp>

#define DEUGLIFY(x)                      \
	struct x##_deleter               \
	{                                \
		void operator()(x * ptr) \
		{                        \
			x##_delete(ptr); \
		}                        \
	};                               \
	using x##_ptr = std::unique_ptr<x, x##_deleter>;

DEUGLIFY(AImage)
DEUGLIFY(AImageReader)
DEUGLIFY(AMediaCodec)

namespace wivrn
{
class shard_accumulator;
}

namespace scenes
{
class stream;
}

namespace wivrn::android
{
class decoder : public wivrn::decoder
{
public:
	struct mapped_hardware_buffer;

private:
	uint8_t stream_index;

	vk::raii::Device & device;

	vk::AndroidHardwareBufferFormatPropertiesANDROID ahb_format;
	vk::raii::SamplerYcbcrConversion ycbcr_conversion = nullptr;
	vk::raii::Sampler ycbcr_sampler = nullptr;
	vk::raii::Sampler plain_sampler = nullptr; // API < 28: linear images need a plain sampler

	std::mutex hbm_mutex;
	std::shared_ptr<AImageReader> image_reader;

	AMediaCodec_ptr media_codec;
	std::weak_ptr<scenes::stream> weak_scene;
	shard_accumulator * accumulator;

	std::thread pump_thread; // API < 28: synchronous MediaCodec pump
	// API < 26: no output surface at all - the codec's own output buffers are the
	// only frames this device's CPU can read (see the constructor).
	bool surfaceless_decode = false;
	// Stream picture size; a surface-less frame is cropped to it.
	uint32_t stream_width = 0;
	uint32_t stream_height = 0;
	// Geometry of the surface-less output format, as the codec reported it.
	uint32_t out_stride = 0;
	uint32_t out_slice_height = 0;
	int32_t out_color_format = 0;
	int32_t out_crop_left = 0;
	int32_t out_crop_top = 0;
	std::atomic<bool> pump_stop{false};

	void on_image_available(AImageReader * reader);
	static void on_image_available(void * context, AImageReader * reader);

	struct input_buffer
	{
		int32_t idx;
		uint64_t frame_index = 0;
		size_t data_size = 0;
		size_t capacity = 0;
		uint8_t * data = nullptr;
	};

	utils::sync_queue<input_buffer> input_buffers;
	input_buffer current_input_buffer; // Only accessed in network thread
	// A frame whose first shard found no codec input buffer free. Its remaining
	// shards are dropped and its feedback reports it as never sent to the decoder,
	// so the encoder re-keys instead of this thread waiting for the decoder to
	// catch up. Only accessed in the network thread.
	std::optional<uint64_t> starved_frame;
	uint64_t starved_frames = 0;
	utils::sync_queue<std::function<bool(void)>> jobs;

	struct frame_info
	{
		wivrn::from_headset::feedback feedback;
		wivrn::to_headset::video_stream_data_shard::view_info_t view_info;
	};
	utils::sync_queue<frame_info> frame_infos;

	std::thread worker;
	static void on_media_error(AMediaCodec *, void * userdata, media_status_t error, int32_t actionCode, const char * detail);
	// Output geometry exactly as the codec reports it: read on whichever thread the
	// codec signals on, published on the job thread that converts with it.
	struct output_geometry
	{
		uint32_t coded_width = 0;
		uint32_t coded_height = 0;
		uint32_t stride = 0;
		uint32_t slice_height = 0;
		int32_t color_format = 0;
		int32_t crop_left = 0;
		int32_t crop_top = 0;
		int32_t crop_right = 0;
		int32_t crop_bottom = 0;
	};

	void apply_output_geometry(output_geometry);
	static void schedule_media_format_changed(AMediaCodec *, void * userdata, AMediaFormat *);
	static void on_media_input_available(AMediaCodec *, void * userdata, int32_t index);
	static void on_media_output_available(AMediaCodec *, void * userdata, int32_t index, AMediaCodecBufferInfo * bufferInfo);

	std::unordered_map<AHardwareBuffer *, std::shared_ptr<mapped_hardware_buffer>> hardware_buffer_map;
	// API < 28 CPU path: linear images recycled between frames (see map_hardware_buffer).
	std::vector<std::shared_ptr<mapped_hardware_buffer>> linear_pool;
	uint64_t linear_epoch = 0;
	// Cached scratch for the API-25 CPU path: the codec's own planes are uncached, so
	// the conversion copies them here once instead of reading them per pixel.
	std::vector<uint8_t> yuv_staging;
	vk::raii::RenderPass renderpass = nullptr;

	// A decoded frame as the CPU upload path sees it: either an AImage handed over by
	// an AImageReader, or the linear bytes of a MediaCodec output buffer when decoding
	// surface-less. The conversion needs nothing but the planes, their strides and the
	// picture size, so one pool and one conversion serve both.
	struct image_source
	{
		AImage * aimage = nullptr; // set only when the buffer can be imported as a hardware buffer
		int32_t format = AIMAGE_FORMAT_YUV_420_888;
		int32_t width = 0;
		int32_t height = 0;
		const uint8_t * plane[3] = {};
		int plane_length[3] = {};
		int row_stride[3] = {1, 1, 1};
		int pixel_stride[3] = {1, 1, 1};
	};

	static image_source source_from_aimage(AImage * image);

	void create_sampler(const AHardwareBuffer_Desc & buffer_desc, vk::AndroidHardwareBufferFormatPropertiesANDROID & ahb_format);
	std::shared_ptr<mapped_hardware_buffer> map_hardware_buffer(const image_source &);

	// Surface-less decode: convert one codec output buffer and hand it to the scene.
	void deliver_output_buffer(int32_t index, const AMediaCodecBufferInfo & info);

	// Hand one dequeued output buffer to the decoder thread, which reads the frame and
	// only then returns the buffer. Both the API 28+ async callback and the older
	// synchronous pump go through here, so a buffer is never released before its bytes
	// have been consumed.
	void queue_output_buffer(AMediaCodec * codec, int32_t index, const AMediaCodecBufferInfo & info);

public:
	decoder(vk::raii::Device & device,
	        vk::raii::PhysicalDevice & physical_device,
	        const wivrn::to_headset::video_stream_description & description,
	        uint8_t stream_index,
	        std::weak_ptr<scenes::stream> scene,
	        shard_accumulator * accumulator);
	~decoder();

	void push_data(std::span<std::span<const uint8_t>> data, uint64_t frame_index, bool partial) override;

	void frame_completed(
	        const wivrn::from_headset::feedback & feedback,
	        const wivrn::to_headset::video_stream_data_shard::view_info_t & view_info) override;

	vk::Sampler sampler() override
	{
		if (*ycbcr_sampler)
			return *ycbcr_sampler;
		return *plain_sampler;
	}

	static void supported_codecs(std::vector<wivrn::video_codec> &);
};

} // namespace wivrn::android
