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

#include "android_decoder.h"
#include "android/jnipp.h"
#include "application.h"
#include "scenes/stream.h"
#include "utils/named_thread.h"
#include <android/hardware_buffer.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include <array>
#include <cassert>
#include <chrono>
#include <format>
#include <magic_enum.hpp>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <mutex>
#include <optional>
#include <ranges>
#include <spdlog/spdlog.h>
#include <thread>
#include <vulkan/vulkan.hpp>
#include <vulkan/vulkan_android.h>
#include <vulkan/vulkan_raii.hpp>

DEUGLIFY(AMediaFormat)

struct wivrn::android::decoder::mapped_hardware_buffer
{
	vk::raii::DeviceMemory memory = nullptr;
	vk::raii::Image vimage = nullptr;
	vk::Extent2D extent{};
	vk::raii::ImageView image_view = nullptr;
	vk::ImageLayout layout = vk::ImageLayout::eUndefined;

	// API < 28 CPU path: a reused linear image stays mapped for the entry's whole
	// life, so a decoded frame never pays for vkAllocateMemory/vkMapMemory again.
	// mapped already includes the linear layout offset; written rows are published
	// with vkFlushMappedMemoryRanges instead of vkUnmapMemory.
	uint8_t * mapped = nullptr;
	size_t row_pitch = 0;
	VkDeviceSize mapped_size = 0;
	uint64_t free_epoch = 0; // map_hardware_buffer call at which it was first seen unused
};

namespace
{
const char * mime(wivrn::video_codec codec)
{
	using c = wivrn::video_codec;
	switch (codec)
	{
		case c::h264:
			return "video/avc";
		case c::h265:
			return "video/hevc";
		case c::av1:
			return "video/av01";
		case c::raw:
			break;
	}
	assert(false);
	__builtin_unreachable();
}

void check(media_status_t status, const char * msg)
{
	if (status != AMEDIA_OK)
	{
		spdlog::error("{}: MediaCodec error {}", msg, (int)status);
		throw std::runtime_error("MediaCodec error");
	}
}

struct android_blit_handle : public decoder::blit_handle
{
	std::shared_ptr<wivrn::android::decoder::mapped_hardware_buffer> vk_data;
	std::shared_ptr<AImageReader> image_reader;
	AImage_ptr aimage;
	android_blit_handle(
	        const wivrn::from_headset::feedback & feedback,
	        const wivrn::to_headset::video_stream_data_shard::view_info_t & view_info,
	        vk::ImageView image_view,
	        vk::Image image,
	        vk::Extent2D extent,
	        vk::ImageLayout & current_layout,
	        decltype(vk_data) vk_data,
	        decltype(image_reader) image_reader,
	        decltype(aimage) aimage) :
	        decoder::blit_handle(feedback, view_info, image_view, image, extent, current_layout),
	        vk_data(vk_data),
	        image_reader(image_reader),
	        aimage(std::move(aimage)) {}
};

} // namespace

namespace wivrn::android
{

decoder::decoder(
        vk::raii::Device & device,
        vk::raii::PhysicalDevice & physical_device,
        const wivrn::to_headset::video_stream_description & description,
        uint8_t stream_index,
        std::weak_ptr<scenes::stream> weak_scene,
        shard_accumulator * accumulator) :
        stream_index(stream_index), device(device), weak_scene(weak_scene), accumulator(accumulator)
{
	spdlog::info("hbm_mutex.native_handle() = {}", (void *)hbm_mutex.native_handle());

	auto width = description.width;
	auto height = description.height / (stream_index == 2 ? 2 : 1);
	stream_width = width;
	stream_height = height;
	int api_level = android_api_level();

	// API 26+ hands the decoder's output to an AImageReader in the PRIVATE format:
	// the buffer it allocates can be imported into Vulkan directly and nothing has to
	// touch the pixels.
	//
	// Older APIs have no such import, so the frame has to reach the CPU - but a reader
	// does not deliver readable pixels on the Vive Focus Plus. Whatever format is
	// requested, its buffers are memory the codec writes on the GPU: the plane pointers
	// handed to the CPU address a buffer of zeros (dumped planes measure luma 100% zero
	// across all 802752 bytes), so the composited picture is green noise. And neither
	// way of influencing that allocation exists on API 25: AImageReader_new refuses
	// RGBA_8888 (-10004), and AImageReader_newWithUsage, which would ask gralloc for
	// CPU-readable storage, is API 26.
	//
	// So API 25 decodes surface-less: MediaCodec keeps its output in its own buffers
	// and AMediaCodec_getOutputBuffer (API 21) hands the CPU bytes it necessarily
	// observes. Everything downstream is unchanged - the upload path just gets its
	// planes from an output buffer instead of an AImage.
	surfaceless_decode = api_level < 26;
	if (not surfaceless_decode)
	{
		AImageReader * ir;
		// Two images is enough here because nothing copies: the render thread imports
		// the hardware buffer and releases the AImage when the frame's fence signals.
		// (The reader-based CPU path this replaces needed four - holding an AImage
		// across a copy saturated a 2-image budget, and AImageReader_acquireLatestImage
		// then failed with MediaCodec error -30002 while delivery stalled for ~1s.)
		check(AImageReader_new(width, height, AIMAGE_FORMAT_PRIVATE, 2, &ir), "AImageReader_new");
		image_reader.reset(ir, AImageReader_deleter{});

		AImageReader_ImageListener listener{this, on_image_available};
		check(AImageReader_setImageListener(ir, &listener), "AImageReader_setImageListener");
	}

	{
		AMediaFormat_ptr format(AMediaFormat_new());
		AMediaFormat_setString(format.get(), AMEDIAFORMAT_KEY_MIME, mime(description.codec[stream_index]));
		// AMediaFormat_setInt32(format.get(), "vendor.qti-ext-dec-low-latency.enable", 1); // Qualcomm low
		// latency mode
		AMediaFormat_setInt32(format.get(), AMEDIAFORMAT_KEY_WIDTH, width);
		AMediaFormat_setInt32(format.get(), AMEDIAFORMAT_KEY_HEIGHT, height);
		AMediaFormat_setString(format.get(), "operating-rate", std::to_string(std::ceil(description.frame_rate)).c_str());
		AMediaFormat_setString(format.get(), "priority", "0");
		if (surfaceless_decode)
		{
			// Ask for linear NV12 instead of letting the codec choose: in buffer mode
			// Qualcomm decoders reach for a tiled surface format, and the conversion
			// reads rows at a constant stride. The format that actually comes back is
			// reported by schedule_media_format_changed, which records the real geometry.
			// 0x15 is COLOR_FormatYUV420SemiPlanar from the Java format constants; the
			// NDK headers never name it.
			AMediaFormat_setInt32(format.get(), AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x15);
		}

		if (surfaceless_decode)
		{
			// The Qualcomm hardware component cannot honour a linear output format in
			// buffer mode on this device: it decodes every frame, then logs
			// "OMX-VDEC-1080P: Failed color conversion" and never returns an output
			// buffer, so exactly one frame ever reaches the client and MediaCodec
			// reports "no buffer" from then on. Google's software component writes
			// plain NV12 into CPU memory, which is what this path reads.
			const std::string_view type = mime(description.codec[stream_index]);
			const char * software = type == "video/hevc" ? "OMX.google.h265.decoder"
			                    : type == "video/avc"    ? "OMX.google.h264.decoder"
			                                             : nullptr;
			if (software != nullptr)
			{
				media_codec.reset(AMediaCodec_createCodecByName(software));
				if (media_codec)
					spdlog::info("Created surface-less decoder {}", software);
			}
		}

		if (not media_codec)
			media_codec.reset(AMediaCodec_createDecoderByType(mime(description.codec[stream_index])));

		if (not media_codec)
			throw std::runtime_error(std::string("Cannot create decoder for MIME type ") + mime(description.codec[stream_index]));

		spdlog::info("Created MediaCodec decoder for {}", mime(description.codec[stream_index]));

		// No window surface-less: the codec produces buffers, not frames.
		ANativeWindow * window = nullptr;

		if (image_reader)
			check(AImageReader_getWindow(image_reader.get(), &window), "AImageReader_getWindow");

		AMediaCodecOnAsyncNotifyCallback callback{
		        .onAsyncInputAvailable = decoder::on_media_input_available,
		        .onAsyncOutputAvailable = decoder::on_media_output_available,
		        .onAsyncFormatChanged = decoder::schedule_media_format_changed,
		        .onAsyncError = decoder::on_media_error,
		};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunreachable-code"
#if __ANDROID_API__ >= 28
		if (true)
		{
			media_status_t cb_status = AMediaCodec_setAsyncNotifyCallback(media_codec.get(), callback, this);
			check(cb_status, "AMediaCodec_setAsyncNotifyCallback");
		}
#endif
#pragma clang diagnostic pop

		check(AMediaCodec_configure(media_codec.get(), format.get(), window, nullptr /* crypto */, 0 /* flags */),
		      "AMediaCodec_configure");

		check(AMediaCodec_start(media_codec.get()), "AMediaCodec_start");
	}

#if __ANDROID_API__ < 28
	if (api_level < 28)
	{
		// AMediaCodec_setAsyncNotifyCallback is API 28+. Older releases get their
		// input buffers dequeued here (push_data fills them) and their output
		// buffers released here, which is what feeds the ImageReader surface.
		pump_thread = std::thread([this, mc = media_codec.get()]() {
			while (not pump_stop)
			{
				try
				{
					ssize_t idx = AMediaCodec_dequeueInputBuffer(mc, 10000);
					if (idx >= 0)
					{
						size_t size = 0;
						uint8_t * data = AMediaCodec_getInputBuffer(mc, idx, &size);
						if (data)
							input_buffers.push(input_buffer{
							        .idx = int32_t(idx),
							        .capacity = size,
							        .data = data,
							});
					}

					AMediaCodecBufferInfo info{};
					ssize_t out = AMediaCodec_dequeueOutputBuffer(mc, &info, 10000);
					if (out >= 0)
					{
						if (surfaceless_decode)
						{
							// No surface consumes these buffers: the bytes are the frame,
							// so the decoder thread has to read them before the buffer
							// goes back.
							queue_output_buffer(mc, int32_t(out), info);
						}
						else if (AMediaCodec_releaseOutputBuffer(mc, out, info.size != 0) != AMEDIA_OK)
							spdlog::error("AMediaCodec_releaseOutputBuffer: MediaCodec error");
						if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
							break;
					}
					else if (out == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
					{
						// Without the async callback this is the only place the output
						// geometry exists: the conversion needs the stride, slice height,
						// crop and colour format the codec settled on.
						AMediaFormat_ptr output_format(AMediaCodec_getOutputFormat(mc));
						schedule_media_format_changed(mc, this, output_format.get());
					}
				}
				catch (const utils::sync_queue_closed &)
				{
					return;
				}
			}
		});
	}
#endif
	worker = utils::named_thread(
	        "decoder-" + std::to_string(stream_index),
	        [this]() {
		        while (true)
		        {
			        try
			        {
				        if (jobs.pop()())
					        return;
			        }
			        catch (const utils::sync_queue_closed & e)
			        {
				        return;
			        }
			        catch (const std::exception & e)
			        {
				        spdlog::error("error in decoder thread: {}", e.what());
			        }
		        }
	        });
}

decoder::~decoder()
{
	pump_stop = true;
	if (image_reader)
		AImageReader_setImageListener(image_reader.get(), nullptr);
	if (media_codec)
	{
		AMediaCodec_stop(media_codec.get());
		jobs.push([]() { return true; });
		if (worker.joinable())
			worker.join();
	}
	input_buffers.close();
	jobs.close();

	if (pump_thread.joinable())
		pump_thread.join();

	if (worker.joinable())
		worker.join();

	spdlog::info("decoder::~decoder");
}

void decoder::push_data(std::span<std::span<const uint8_t>> data, uint64_t frame_index, bool partial)
{
	if (starved_frame)
	{
		if (*starved_frame == frame_index)
			return;
		if (frame_index > *starved_frame)
			// Its last shard never arrived, so it is already lost; do not let it
			// suppress every frame after it.
			starved_frame.reset();
	}

	if (current_input_buffer.data == nullptr)
	{
		auto buffer = input_buffers.pop_for(std::chrono::milliseconds(20));
		if (!buffer)
		{
			// Codec input buffers come back only once the decoder has consumed
			// what was queued in them, so whenever decoding is slower than the
			// encoder is offering frames they are all in flight. Waiting for one
			// here blocks the thread that drains the network socket: the receive
			// buffer fills, later shards are dropped by the kernel for good, and
			// the session never recovers. Dropping the frame keeps the socket
			// draining, and frame_completed reports the loss so the encoder can
			// re-key.
			starved_frame = frame_index;
			if (starved_frames++ % 30 == 0)
				spdlog::warn("no decoder input buffer for frame {}, dropping it ({} dropped)", frame_index, starved_frames);
			return;
		}
		current_input_buffer = *buffer;
	}
	else if (current_input_buffer.frame_index != frame_index)
	{
		// Reuse the input buffer, discard existing data
		current_input_buffer.data_size = 0;
	}
	current_input_buffer.frame_index = frame_index;

	for (const auto & sub_data: data)
	{
		if (current_input_buffer.data_size + sub_data.size() > current_input_buffer.capacity)
		{
			spdlog::error("data to decode is larger than decoder buffer, skipping frame");
			return;
		}

		memcpy(current_input_buffer.data + current_input_buffer.data_size, sub_data.data(), sub_data.size());
		current_input_buffer.data_size += sub_data.size();
	}

	if (partial)
		return;

	jobs.push([=, idx = current_input_buffer.idx, data_size = current_input_buffer.data_size, mc = media_codec.get()]() {
		uint64_t timestamp = frame_index * 10'000;
		auto status = AMediaCodec_queueInputBuffer(mc, idx, 0, data_size, timestamp, 0);
		if (status != AMEDIA_OK)
			spdlog::error("AMediaCodec_queueInputBuffer: MediaCodec error {}({})",
			              int(status),
			              std::string(magic_enum::enum_name(status)).c_str());
		return false;
	});
	current_input_buffer = input_buffer{};
}

void decoder::frame_completed(const wivrn::from_headset::feedback & feedback, const wivrn::to_headset::video_stream_data_shard::view_info_t & view_info)
{
	if (starved_frame and *starved_frame == feedback.frame_index)
	{
		// push_data could not hand this frame to the decoder. Report it with the
		// timestamps the accumulator gathered and sent_to_decoder left at 0: that
		// is what tells the encoder this frame never reached the decoder, so it
		// re-keys instead of continuing to predict from a frame that does not exist.
		starved_frame.reset();
		auto lost = feedback;
		lost.sent_to_decoder = 0;
		lost.received_from_decoder = 0;
		if (auto scene = weak_scene.lock())
			scene->send_feedback(lost);
		return;
	}

	if (not media_codec)
	{
		// If media_codec is not initialized, frame processing ends here
		if (auto scene = weak_scene.lock())
			scene->send_feedback(feedback);
	}

	// nothing required for decoder, mediacodec will callback when done
	frame_infos.push(frame_info{
	        .feedback = feedback,
	        .view_info = view_info,
	});
}

void decoder::on_image_available(void * context, AImageReader * reader)
{
	try
	{
		static_cast<decoder *>(context)->on_image_available(reader);
	}
	catch (std::exception & e)
	{
		spdlog::error("Exception in decoder::on_image_available: {}", e.what());
	}
}

void decoder::on_image_available(AImageReader * reader)
{
	assert(reader == image_reader.get());
	// Executed on image reader thread

	decltype(android_blit_handle::aimage) image;
	// Declared outside the try: once the frame's info is popped off the queue it is
	// the only thing that will ever carry its feedback back to the PC. If the plane
	// copy or the Vulkan mapping throws and that feedback is dropped with it, the
	// server never releases the image the frame was encoded into and the compositor
	// recovers images only through its timeout - a stream of a fraction of a frame
	// per second, with nothing in the client log because the catch below is silent.
	std::optional<frame_info> info;
	try
	{
		AImage * tmp;
		check(AImageReader_acquireLatestImage(image_reader.get(), &tmp), "AImageReader_acquireLatestImage");
		image.reset(tmp);

		// Delivery gap and per-frame cost, sampled once per 60 frames on each decoder
		// thread. Whether the ceiling is the codec handing frames over or the work done
		// here is only visible as a split, and at ~50 frames/s per eye the unthrottled
		// version of these lines would cost more than the frame it describes.
		thread_local std::chrono::steady_clock::time_point previous;
		thread_local uint64_t profile_count = 0;
		const auto entered = std::chrono::steady_clock::now();
		const long gap_us = previous.time_since_epoch().count() == 0
		                            ? 0
		                            : std::chrono::duration_cast<std::chrono::microseconds>(entered - previous).count();
		previous = entered;

		int64_t fake_timestamp_ns;
		check(AImage_getTimestamp(image.get(), &fake_timestamp_ns), "AImage_getTimestamp");
		uint64_t frame_index = (fake_timestamp_ns + 5'000'000) / (10'000'000);

		frame_infos.drop_until([frame_index](auto & x) { return x.feedback.frame_index >= frame_index; });

		info = frame_infos.pop_if([frame_index](auto & x) { return x.feedback.frame_index == frame_index; });

		if (!info)
		{
			spdlog::warn("No frame info for frame {}, dropping frame", frame_index);
			return;
		}

		assert(info->feedback.frame_index == frame_index);

		auto vk_data = map_hardware_buffer(source_from_aimage(image.get()));

		const long work_us = std::chrono::duration_cast<std::chrono::microseconds>(
		                             std::chrono::steady_clock::now() - entered)
		                             .count();
		if ((profile_count++ % 60) == 0)
			spdlog::info("Decoded frame profile #{}: {} ms since the previous frame arrived, {} ms to map and convert",
			             profile_count,
			             gap_us / 1000,
			             work_us / 1000);

		// The PRIVATE buffer Vulkan imported lives in this AImage, so it stays pinned
		// in the blit handle until the frame's fence signals - releasing it earlier
		// would hand the reader back a buffer the GPU is still sampling.

		auto handle = std::make_shared<android_blit_handle>(
		        info->feedback,
		        info->view_info,
		        *vk_data->image_view,
		        *vk_data->vimage,
		        vk_data->extent,
		        vk_data->layout,
		        std::move(vk_data),
		        image_reader,
		        std::move(image));

		if (auto scene = weak_scene.lock())
			scene->push_blit_handle(accumulator, std::move(handle));

		// The blit handle copied the feedback and reports it when the frame's fence
		// signals, so this path has nothing left to return.
		info.reset();
	}
	catch (std::exception & e)
	{
		static uint64_t drop_log = 0;
		if ((drop_log++ % 60) == 0)
			spdlog::warn("Dropped decoded frame ({} so far): {}", drop_log, e.what());
	}
	catch (...)
	{
		static uint64_t drop_log = 0;
		if ((drop_log++ % 60) == 0)
			spdlog::warn("Dropped decoded frame ({} so far): unknown exception", drop_log);
	}

	// Feedback the blit handle never took: hand it back so the server releases the
	// image this frame was encoded into instead of waiting for its frame timeout.
	if (info)
	{
		if (auto scene = weak_scene.lock())
			scene->send_feedback(info->feedback);
	}
}

void decoder::create_sampler(const AHardwareBuffer_Desc & buffer_desc, vk::AndroidHardwareBufferFormatPropertiesANDROID & ahb_format)
{
	assert(ahb_format.externalFormat != 0);
	spdlog::info("AndroidHardwareBufferProperties");
	spdlog::info("  Vulkan format: {}", vk::to_string(ahb_format.format));
	spdlog::info("  External format: {:#x}", ahb_format.externalFormat);
	spdlog::info("  Format features: {}", vk::to_string(ahb_format.formatFeatures));
	spdlog::info("  samplerYcbcrConversionComponents: ({}, {}, {}, {})",
	             vk::to_string(ahb_format.samplerYcbcrConversionComponents.r),
	             vk::to_string(ahb_format.samplerYcbcrConversionComponents.g),
	             vk::to_string(ahb_format.samplerYcbcrConversionComponents.b),
	             vk::to_string(ahb_format.samplerYcbcrConversionComponents.a));
	spdlog::info("  Suggested YCbCr model: {}", vk::to_string(ahb_format.suggestedYcbcrModel));
	spdlog::info("  Suggested YCbCr range: {}", vk::to_string(ahb_format.suggestedYcbcrRange));
	spdlog::info("  Suggested X chroma offset: {}", vk::to_string(ahb_format.suggestedXChromaOffset));
	spdlog::info("  Suggested Y chroma offset: {}", vk::to_string(ahb_format.suggestedYChromaOffset));

	vk::Filter yuv_filter;
	if (ahb_format.formatFeatures & vk::FormatFeatureFlagBits::eSampledImageYcbcrConversionLinearFilter)
		yuv_filter = vk::Filter::eLinear;
	else
		yuv_filter = vk::Filter::eNearest;

	// Create VkSamplerYcbcrConversion
	vk::StructureChain ycbcr_create_info{
	        vk::SamplerYcbcrConversionCreateInfo{
	                .format = vk::Format::eUndefined,
	                .ycbcrModel = ahb_format.suggestedYcbcrModel,
	                .ycbcrRange = ahb_format.suggestedYcbcrRange,
	                .components = ahb_format.samplerYcbcrConversionComponents,
	                .xChromaOffset = ahb_format.suggestedXChromaOffset,
	                .yChromaOffset = ahb_format.suggestedYChromaOffset,
	                .chromaFilter = yuv_filter,
	        },
	        vk::ExternalFormatANDROID{
	                .externalFormat = ahb_format.externalFormat,
	        },
	};

	// suggested values from decoder don't actually read the metadata, so it's garbage
	ycbcr_create_info.get<vk::SamplerYcbcrConversionCreateInfo>().ycbcrRange = vk::SamplerYcbcrRange::eItuFull;
	ycbcr_create_info.get<vk::SamplerYcbcrConversionCreateInfo>().ycbcrModel = vk::SamplerYcbcrModelConversion::eYcbcr709;

	ycbcr_conversion = vk::raii::SamplerYcbcrConversion(device, ycbcr_create_info.get<vk::SamplerYcbcrConversionCreateInfo>());

	// Create VkSampler
	vk::StructureChain sampler_info{
	        vk::SamplerCreateInfo{
	                .magFilter = yuv_filter,
	                .minFilter = yuv_filter,
	                .mipmapMode = vk::SamplerMipmapMode::eNearest,
	                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
	                .mipLodBias = 0.0f,
	                .anisotropyEnable = VK_FALSE,
	                .maxAnisotropy = 1,
	                .compareEnable = VK_FALSE,
	                .compareOp = vk::CompareOp::eNever,
	                .minLod = 0.0f,
	                .maxLod = 0.0f,
	                .borderColor = vk::BorderColor::eFloatOpaqueWhite, // TODO TBC
	                .unnormalizedCoordinates = VK_FALSE,
	        },
	        vk::SamplerYcbcrConversionInfo{
	                .conversion = *ycbcr_conversion,
	        },
	};

	ycbcr_sampler = vk::raii::Sampler(device, sampler_info.get());
}

#ifdef __ARM_NEON
// Eight luma pixels per iteration of the API-25 colour conversion: the scalar loop
// needs about 30 cycles a pixel here, which is what caps an 832x896 eye near
// 25 frames/s. Same coefficients, same arithmetic shift and same clamp as the scalar
// path - the caller checks the two agree on the first frame and stays scalar if they
// ever differ. Returns how many leading pixels it wrote, always a multiple of eight,
// so whatever the width leaves over is left to the scalar loop.
static uint32_t convert_yuv420_neon_row(const uint8_t * src_y, const uint8_t * src_u, const uint8_t * src_v, uint8_t * out, uint32_t pixels, int chroma_pixel_stride, bool shared_chroma)
{
	const int16x8_t bias = vdupq_n_s16(128);
	const uint8x8_t opaque = vdup_n_u8(255);

	// Clamp to a byte. The products need 32-bit lanes (1436 * 127 overflows int16),
	// so narrow 32 -> 16 -> 8 once the value is already in range.
	const auto narrow8 = [](int32x4_t lo, int32x4_t hi) {
		const uint16x4_t l = vqmovn_s32(vminq_s32(vmaxq_s32(lo, vdupq_n_s32(0)), vdupq_n_s32(255)));
		const uint16x4_t h = vqmovn_s32(vminq_s32(vmaxq_s32(hi, vdupq_n_s32(0)), vdupq_n_s32(255)));
		return vmovn_u16(vcombine_u16(l, h));
	};

	uint32_t x = 0;
	for (; x + 8 <= pixels; x += 8)
	{
		const int16x8_t Y = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(src_y + x)));

		// Eight luma pixels need the four chroma samples for x/2 wherever the codec
		// put them. This device reports a chroma pixel stride of three, which is
		// neither planar nor NV12; a table lookup gathers them in one instruction
		// either way, and the first-frame comparison in the caller is what proves the
		// gather agrees with the scalar indexing rather than my reading of it.
		static const uint8x8_t gather_planar = {0, 0, 1, 1, 2, 2, 3, 3};
		static const uint8x8_t gather_nv12_u = {0, 0, 2, 2, 4, 4, 6, 6};
		static const uint8x8_t gather_nv12_v = {1, 1, 3, 3, 5, 5, 7, 7};
		static const uint8x8_t gather_stride3 = {0, 0, 3, 3, 6, 6, 9, 9};

		uint8x8_t chroma_u;
		uint8x8_t chroma_v;
		if (chroma_pixel_stride == 3)
		{
			// Samples sit at 0, 3, 6 and 9 of a twelve byte run, so the gather reaches
			// across two eight byte registers. Sixteen bytes from a 1280 byte row
			// cannot overrun the staging buffer.
			const size_t chroma_x = (size_t)(x >> 1) * 3;
			chroma_u = vtbl2_u8({vld1_u8(src_u + chroma_x), vld1_u8(src_u + chroma_x + 8)}, gather_stride3);
			chroma_v = vtbl2_u8({vld1_u8(src_v + chroma_x), vld1_u8(src_v + chroma_x + 8)}, gather_stride3);
		}
		else if (shared_chroma)
		{
			// NV12: the eight bytes at x are exactly the pairs these pixels need.
			const uint8x8_t pairs = vld1_u8(src_u + x);
			chroma_u = vtbl1_u8(pairs, gather_nv12_u);
			chroma_v = vtbl1_u8(pairs, gather_nv12_v);
		}
		else
		{
			// Planar: four consecutive samples per component, taken as a scalar word so
			// the last group of a row cannot read past the plane.
			uint32_t u4;
			uint32_t v4;
			memcpy(&u4, src_u + (x >> 1), sizeof(u4));
			memcpy(&v4, src_v + (x >> 1), sizeof(v4));
			chroma_u = vtbl1_u8(vreinterpret_u8_u32(vdup_n_u32(u4)), gather_planar);
			chroma_v = vtbl1_u8(vreinterpret_u8_u32(vdup_n_u32(v4)), gather_planar);
		}
		const int16x8_t U = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(chroma_u)), bias);
		const int16x8_t V = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(chroma_v)), bias);

		const int32x4_t Yl = vmovl_s16(vget_low_s16(Y));
		const int32x4_t Yh = vmovl_s16(vget_high_s16(Y));
		const int32x4_t Ul = vmovl_s16(vget_low_s16(U));
		const int32x4_t Uh = vmovl_s16(vget_high_s16(U));
		const int32x4_t Vl = vmovl_s16(vget_low_s16(V));
		const int32x4_t Vh = vmovl_s16(vget_high_s16(V));

		const uint8x8_t R = narrow8(vaddq_s32(Yl, vshrq_n_s32(vmulq_n_s32(Vl, 1436), 10)),
		                            vaddq_s32(Yh, vshrq_n_s32(vmulq_n_s32(Vh, 1436), 10)));
		const uint8x8_t G = narrow8(vsubq_s32(Yl, vshrq_n_s32(vaddq_s32(vmulq_n_s32(Ul, 352), vmulq_n_s32(Vl, 731)), 10)),
		                            vsubq_s32(Yh, vshrq_n_s32(vaddq_s32(vmulq_n_s32(Uh, 352), vmulq_n_s32(Vh, 731)), 10)));
		const uint8x8_t B = narrow8(vaddq_s32(Yl, vshrq_n_s32(vmulq_n_s32(Ul, 1815), 10)),
		                            vaddq_s32(Yh, vshrq_n_s32(vmulq_n_s32(Uh, 1815), 10)));

		// vk::Format::eB8G8R8A8Unorm is B, G, R, 255 in memory.
		const uint8x8x4_t bgra = {B, G, R, opaque};
		vst4_u8(out + x * 4, bgra);
	}
	return x;
}
#endif

// Everything the upload path needs to know about a reader image. The plane pointers
// are valid only while the AImage is alive, which is the case for the whole of
// map_hardware_buffer.
decoder::image_source decoder::source_from_aimage(AImage * image)
{
	image_source src;
	src.aimage = image;
	AImage_getFormat(image, &src.format);
	AImage_getWidth(image, &src.width);
	AImage_getHeight(image, &src.height);
	for (int plane = 0; plane < 3; ++plane)
	{
		uint8_t * data = nullptr;
		int length = 0;
		if (AImage_getPlaneData(image, plane, &data, &length) != AMEDIA_OK)
			continue;
		src.plane[plane] = data;
		src.plane_length[plane] = length;
		AImage_getPlaneRowStride(image, plane, &src.row_stride[plane]);
		AImage_getPlanePixelStride(image, plane, &src.pixel_stride[plane]);
	}
	return src;
}

std::shared_ptr<decoder::mapped_hardware_buffer> decoder::map_hardware_buffer(const image_source & src)
{
	std::unique_lock lock(hbm_mutex);

	int api_level = android_api_level();

#if __ANDROID_API__ >= 28
	// Only an AImage carries a hardware buffer, so a surface-less output buffer always
	// takes the upload path below.
	if (src.aimage and api_level >= 28)
	{
		// API 28+: Use AImage_getHardwareBuffer with AHardwareBuffer_describe
		AHardwareBuffer * hardware_buffer = nullptr;
		media_status_t hb_status = AImage_getHardwareBuffer(src.aimage, &hardware_buffer);
		check(hb_status, "AImage_getHardwareBuffer");

		AHardwareBuffer_Desc buffer_desc{};
		media_status_t desc_status = AHardwareBuffer_describe(hardware_buffer, &buffer_desc);

		auto [properties, format_properties] = device.getAndroidHardwareBufferPropertiesANDROID<vk::AndroidHardwareBufferPropertiesANDROID, vk::AndroidHardwareBufferFormatPropertiesANDROID>(*hardware_buffer);
#else
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunreachable-code"
// The null dereference below is an argument inside a branch that can never be taken; it
// exists only so this code typechecks against an NDK that lacks AImage_getHardwareBuffer,
// and clang flags the reference binding regardless of the branch.
#pragma clang diagnostic ignored "-Wnull-dereference"
	if (false)
	{
		// API < 28: never taken, this only keeps the shared code below compiling when
		// AImage_getHardwareBuffer and AHardwareBuffer_describe are unavailable
		AHardwareBuffer * hardware_buffer = nullptr;
		AHardwareBuffer_Desc buffer_desc{};
		auto [properties, format_properties] = device.getAndroidHardwareBufferPropertiesANDROID<vk::AndroidHardwareBufferPropertiesANDROID, vk::AndroidHardwareBufferFormatPropertiesANDROID>(*(AHardwareBuffer *)nullptr);
#pragma clang diagnostic pop
#endif
		if (!*ycbcr_sampler || memcmp(&ahb_format, &format_properties, sizeof(format_properties)))
		{
			memcpy(&ahb_format, &format_properties, sizeof(format_properties));
			spdlog::info("decoded image size: {}x{}", buffer_desc.width, buffer_desc.height);
			create_sampler(buffer_desc, ahb_format);
			hardware_buffer_map.clear();
		}

		auto it = hardware_buffer_map.find(hardware_buffer);
		if (it != hardware_buffer_map.end())
			return it->second;

		vk::StructureChain img_info{
		        vk::ImageCreateInfo{
		                .flags = {},
		                .imageType = vk::ImageType::e2D,
		                .format = vk::Format::eUndefined,
		                .extent = {buffer_desc.width, buffer_desc.height, 1},
		                .mipLevels = 1,
		                .arrayLayers = 1,
		                .samples = vk::SampleCountFlagBits::e1,
		                .tiling = vk::ImageTiling::eOptimal,
		                .usage = vk::ImageUsageFlagBits::eSampled,
		                .sharingMode = vk::SharingMode::eExclusive,
		                .initialLayout = vk::ImageLayout::eUndefined,
		        },
		        vk::ExternalMemoryImageCreateInfo{
		                .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eAndroidHardwareBufferANDROID,
		        },
		        vk::ExternalFormatANDROID{
		                .externalFormat = format_properties.externalFormat,
		        },
		};

		vk::raii::Image vimage(device, img_info.get());

		assert(properties.memoryTypeBits != 0);
		vk::StructureChain mem_info{
		        vk::MemoryAllocateInfo{
		                .allocationSize = properties.allocationSize,
		                .memoryTypeIndex = (uint32_t)(ffs(properties.memoryTypeBits) - 1),
		        },
		        vk::MemoryDedicatedAllocateInfo{
		                .image = *vimage,
		        },
		        vk::ImportAndroidHardwareBufferInfoANDROID{
		                .buffer = hardware_buffer,
		        },
		};

		vk::raii::DeviceMemory memory(device, mem_info.get());

		vimage.bindMemory(*memory, 0);

		vk::StructureChain iv_info{
		        vk::ImageViewCreateInfo{
		                .image = *vimage,
		                .viewType = vk::ImageViewType::e2D,
		                .format = vk::Format::eUndefined,
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .baseMipLevel = 0,
		                        .levelCount = 1,
		                        .baseArrayLayer = 0,
		                        .layerCount = 1,
		                },
		        },
		        vk::SamplerYcbcrConversionInfo{
		                .conversion = *ycbcr_conversion,
		        },
		};

		application::ignore_debug_reports_for(*vimage);
		vk::raii::ImageView image_view(device, iv_info.get());
		application::unignore_debug_reports_for(*vimage);

		auto handle = std::make_shared<mapped_hardware_buffer>();
		handle->vimage = std::move(vimage);
		handle->image_view = std::move(image_view);
		handle->memory = std::move(memory);
		handle->extent = vk::Extent2D{
		        .width = buffer_desc.width,
		        .height = buffer_desc.height,
		};

		hardware_buffer_map[hardware_buffer] = handle;
		return handle;
	}
	else
	{
		// A CPU-visible frame: copy its planes into a linear image the GPU can read.

		// The defoveator passes decoder samplers as immutable samplers; the Adreno
		// driver dereferences them while assigning pipeline-layout bindings, so a
		// null sampler crashes in vkCreatePipelineLayout. The linear-image path
		// below has no Ycbcr conversion, so create a plain sampler once.
		if (!*plain_sampler)
		{
			plain_sampler = vk::raii::Sampler(device, vk::SamplerCreateInfo{
			                                                  .magFilter = vk::Filter::eLinear,
			                                                  .minFilter = vk::Filter::eLinear,
			                                                  .mipmapMode = vk::SamplerMipmapMode::eNearest,
			                                                  .addressModeU = vk::SamplerAddressMode::eClampToEdge,
			                                                  .addressModeV = vk::SamplerAddressMode::eClampToEdge,
			                                                  .addressModeW = vk::SamplerAddressMode::eClampToEdge,
			                                                  .anisotropyEnable = false,
			                                                  .maxAnisotropy = 1,
			                                                  .compareEnable = false,
			                                                  .minLod = 0,
			                                                  .maxLod = 0,
			                                          });
			spdlog::info("Created plain sampler for API < 28 decode path");
		}
		int32_t format = src.format;
		int32_t width = src.width;
		int32_t height = src.height;

		vk::Format vk_format = vk::Format::eR8G8B8A8Unorm;
		if (format == AIMAGE_FORMAT_YUV_420_888)
			vk_format = vk::Format::eB8G8R8A8Unorm;

		// Reusing the linear image is what makes this path affordable: vkCreateImage
		// plus vkAllocateMemory plus vkMapMemory of a ~3 MB host-visible buffer costs
		// an order of magnitude more per frame than the pixel conversion itself.
		constexpr size_t linear_pool_max = 4;
		const uint64_t epoch = ++linear_epoch;
		std::shared_ptr<mapped_hardware_buffer> handle;
		const auto profile_start = std::chrono::steady_clock::now();
		bool profile_reused = false;
		{
			// Deliberately unlocked: map_hardware_buffer takes hbm_mutex at entry and
			// holds it to the end, so locking it again here self-deadlocks the image
			// reader thread on the first decoded frame - the codec's output queue then
			// fills and the stream dies without a single log line.
			for (auto & pooled: linear_pool)
			{
				if (pooled->extent.width != uint32_t(width) or pooled->extent.height != uint32_t(height))
					continue;
				// use_count()==1 means only the pool holds it, so the render loop
				// stopped sampling it. Reuse it only once it has been free across two
				// frames: the writes below must not land in an image the GPU is still
				// reading, which is a stricter rule than destroying the entry needed.
				if (pooled.use_count() > 1)
				{
					pooled->free_epoch = 0;
					continue;
				}
				if (pooled->free_epoch == 0)
				{
					pooled->free_epoch = epoch;
					continue;
				}
				if (epoch - pooled->free_epoch < 2)
					continue;
				pooled->free_epoch = 0;
				profile_reused = true;
				handle = pooled;
				break;
			}
		}

		const auto profile_alloc_end = std::chrono::steady_clock::now();
		auto profile_stage_end = profile_alloc_end;
		auto profile_loop_end = profile_alloc_end;

		// Convert from AImage planes to Vulkan image
		uint8_t * dst = nullptr;
		size_t dst_row_pitch = 0;
		if (not handle)
		{
			vk::ImageCreateInfo img_info{
			        .flags = {},
			        .imageType = vk::ImageType::e2D,
			        .format = vk_format,
			        .extent = {static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1},
			        .mipLevels = 1,
			        .arrayLayers = 1,
			        .samples = vk::SampleCountFlagBits::e1,
			        .tiling = vk::ImageTiling::eLinear,
			        .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
			        .sharingMode = vk::SharingMode::eExclusive,
			        .initialLayout = vk::ImageLayout::eUndefined,
			};

			vk::raii::Image vimage(device, img_info);

			auto [mem_reqs, dedicated] = device.getImageMemoryRequirements2<vk::MemoryRequirements2, vk::MemoryDedicatedRequirements>({.image = *vimage});
			vk::MemoryAllocateInfo mem_info{
			        .allocationSize = mem_reqs.memoryRequirements.size,
			        .memoryTypeIndex = (uint32_t)(ffs(mem_reqs.memoryRequirements.memoryTypeBits) - 1),
			};

			vk::raii::DeviceMemory memory(device, mem_info);
			vimage.bindMemory(*memory, 0);

			void * mapped = nullptr;
			VkResult map_result = vkMapMemory(*device, *memory, 0, mem_reqs.memoryRequirements.size, 0, &mapped);
			if (map_result != VK_SUCCESS)
				throw std::runtime_error("vkMapMemory failed");

			// Linear images have a driver-chosen row pitch, not width * bytes_per_pixel
			vk::SubresourceLayout linear_layout = vimage.getSubresourceLayout(vk::ImageSubresource{
			        vk::ImageAspectFlagBits::eColor,
			        0,
			        0});

			vk::raii::ImageView image_view(device, vk::ImageViewCreateInfo{
			                                               .image = *vimage,
			                                               .viewType = vk::ImageViewType::e2D,
			                                               .format = vk_format,
			                                               .components = {vk::ComponentSwizzle::eR, vk::ComponentSwizzle::eG, vk::ComponentSwizzle::eB, vk::ComponentSwizzle::eA},
			                                               .subresourceRange = {
			                                                       .aspectMask = vk::ImageAspectFlagBits::eColor,
			                                                       .baseMipLevel = 0,
			                                                       .levelCount = 1,
			                                                       .baseArrayLayer = 0,
			                                                       .layerCount = 1,
			                                               },
			                                       });

			handle = std::make_shared<mapped_hardware_buffer>();
			handle->vimage = std::move(vimage);
			handle->image_view = std::move(image_view);
			handle->memory = std::move(memory);
			handle->extent = vk::Extent2D{
			        .width = static_cast<uint32_t>(width),
			        .height = static_cast<uint32_t>(height),
			};
			// Kept mapped for the entry's whole life.
			handle->mapped = static_cast<uint8_t *>(mapped) + linear_layout.offset;
			handle->row_pitch = linear_layout.rowPitch;
			handle->mapped_size = mem_reqs.memoryRequirements.size;

			if (linear_pool.size() < linear_pool_max)
				linear_pool.push_back(handle);
			// Above the cap the entry is still usable, it is simply not recycled.
		}

		dst = handle->mapped;
		dst_row_pitch = handle->row_pitch;

		switch (format)
		{
			case AIMAGE_FORMAT_YUV_420_888: {
				// YUV420: the source has already resolved the plane pointers and
				// strides - from the AImage plane API, or from the geometry the codec
				// reported for its own output buffers.
				const uint8_t * y_data = src.plane[0];
				const int y_data_length = src.plane_length[0];
				const int y_row_stride = src.row_stride[0];

				const uint8_t * u_data = src.plane[1];
				const int u_data_length = src.plane_length[1];
				const int u_row_stride = src.row_stride[1];
				const int u_pixel_stride = src.pixel_stride[1];

				const uint8_t * v_data = src.plane[2];
				int v_data_length = src.plane_length[2];
				int v_row_stride = src.row_stride[2];
				const int v_pixel_stride = src.pixel_stride[2];

				if (not y_data or not u_data or not v_data)
					throw std::runtime_error("decoded frame has no readable planes");

				// Semi-planar: two chroma planes whose pixel stride is 2 is one interleaved
				// UV plane by definition. This codec nevertheless reports plane 2 a whole
				// chroma plane past plane 1 - measured 401343 bytes for an 896x448 chroma
				// plane, one plane minus 65 bytes - rather than one byte past it, so
				// following that pointer reads whatever follows the UV plane and the
				// conversion turns the picture green. Derive V from U whenever both chroma
				// planes are strided by two.
				const bool interleaved_uv = u_pixel_stride == 2 && v_pixel_stride == 2;
				if (interleaved_uv)
				{
					v_data = u_data + 1;
					v_data_length = u_data_length > 0 ? u_data_length - 1 : 0;
					v_row_stride = u_row_stride;
				}

				// The codec's planes are uncached. Reading them byte at a time measured
				// ~640 ms for one 832x896 frame - the whole throughput ceiling of this
				// path - and reading them with the vector path's 16-byte loads is still
				// 87-117 ms, so wide loads do not rescue an uncached source. One memcpy per
				// plane (~20 ms) pays the bus cost once into cached scratch, and the
				// conversion then costs 4-8 ms; converting in place instead costs more than
				// the copy it saves.
#ifdef __ARM_NEON
				thread_local bool neon_ok = true;
				const bool shared_chroma = interleaved_uv;
				const bool planar = u_pixel_stride == 1 && v_pixel_stride == 1;
				const bool stride3 = u_pixel_stride == 3 && v_pixel_stride == 3;
				const bool vectorize = (shared_chroma || planar || stride3) && neon_ok;
#else
				const bool shared_chroma = false;
				const bool vectorize = false;
#endif
				size_t staged_bytes = 0;
				{
					const size_t chroma_rows = (height + 1) / 2;
					const size_t y_bytes = std::min<size_t>((size_t)y_row_stride * height, y_data_length);
					const size_t u_bytes = std::min<size_t>((size_t)u_row_stride * chroma_rows, u_data_length);
					// Interleaved UV is a single plane: V sits inside the bytes copied for
					// U, so a second chroma buffer must neither be reserved nor copied -
					// copying the reported plane-2 pointer is what read out of bounds here.
					const size_t v_bytes = interleaved_uv ? 0 : std::min<size_t>((size_t)v_row_stride * chroma_rows, v_data_length);
					if (yuv_staging.size() < y_bytes + u_bytes + v_bytes)
						yuv_staging.resize(y_bytes + u_bytes + v_bytes);
					uint8_t * y_staged = yuv_staging.data();
					uint8_t * u_staged = y_staged + y_bytes;
					uint8_t * v_staged = interleaved_uv ? u_staged + 1 : u_staged + u_bytes;
					// Whole rows, one memcpy each. Copying only the used span of each row
					// (1280 byte rows hold an 832 pixel picture, so 1.86 MB instead of
					// 2.29 MB) measured the same 19-20 ms: these reads run at about
					// 100 MB/s whatever their volume, which is a per-access floor on CPU
					// reads of the codec's buffer, not a bandwidth limit. The wide copy is
					// the simpler one, so it stays.
					memcpy(y_staged, y_data, y_bytes);
					memcpy(u_staged, u_data, u_bytes);
					if (v_bytes != 0)
						memcpy(v_staged, v_data, v_bytes);
					staged_bytes = y_bytes + u_bytes + v_bytes;

					y_data = y_staged;
					u_data = u_staged;
					v_data = v_staged;
				}
				profile_stage_end = std::chrono::steady_clock::now();

				// Once per decoder thread: which plane layout this codec actually hands
				// over, because that is what decides whether the vector path can run, and
				// how much the staging copy moves, so its bandwidth comes out of the
				// timings without another build.
				thread_local bool layout_logged = false;
				if (!layout_logged)
				{
					layout_logged = true;
					spdlog::info("Decoded YUV planes: {}x{}, row strides y {} u {} v {}, pixel strides u {} v {}, interleaved {}, v {} bytes after u, {} bytes staged",
					             width,
					             height,
					             y_row_stride,
					             u_row_stride,
					             v_row_stride,
					             u_pixel_stride,
					             v_pixel_stride,
					             interleaved_uv,
					             v_data - u_data,
					             staged_bytes);
				}

				// BT.601 conversion in fixed point (coefficients scaled by 1024), factored
				// into a row helper so the vector path can own whole groups of eight
				// pixels, this can finish each row, and the first-frame check below can run
				// the same arithmetic into a reference buffer.
				const auto scalar_row = [&](uint8_t * out, uint32_t y, uint32_t x_from) {
					const uint8_t * src_y = y_data + (size_t)y * y_row_stride;
					const uint8_t * src_u = u_data + (size_t)(y >> 1) * u_row_stride;
					const uint8_t * src_v = v_data + (size_t)(y >> 1) * v_row_stride;

					for (uint32_t x = x_from; x < width; x++)
					{
						int Y = src_y[x];
						int U = src_u[(x >> 1) * u_pixel_stride] - 128;
						int V = src_v[(x >> 1) * v_pixel_stride] - 128;

						int R = Y + ((1436 * V) >> 10);
						int G = Y - ((352 * U + 731 * V) >> 10);
						int B = Y + ((1815 * U) >> 10);

						out[(size_t)x * 4 + 0] = std::clamp(B, 0, 255);
						out[(size_t)x * 4 + 1] = std::clamp(G, 0, 255);
						out[(size_t)x * 4 + 2] = std::clamp(R, 0, 255);
						out[(size_t)x * 4 + 3] = 255;
					}
				};

#ifdef __ARM_NEON
				// Interleaved NV12 is what this codec delivers; any other layout stays
				// scalar. The first frame on each decoder thread is converted twice, once
				// per path: nobody can look at the pixels on this device, so the vector
				// path earns its place by producing byte-identical output, and one
				// differing byte demotes that thread to scalar for the whole session.
				thread_local bool neon_checked = false;
				const uint32_t vector_width = vectorize ? width & ~7u : 0;
				if (vector_width != 0)
					for (uint32_t y = 0; y < height; y++)
						convert_yuv420_neon_row(y_data + (size_t)y * y_row_stride,
						                        u_data + (size_t)(y >> 1) * u_row_stride,
						                        v_data + (size_t)(y >> 1) * v_row_stride,
						                        dst + (size_t)y * dst_row_pitch,
						                        vector_width,
						                        u_pixel_stride,
						                        shared_chroma);

				if (vector_width != 0 && !neon_checked)
				{
					neon_checked = true;
					std::vector<uint8_t> reference((size_t)dst_row_pitch * height);
					for (uint32_t y = 0; y < height; y++)
						scalar_row(reference.data() + (size_t)y * dst_row_pitch, y, 0);

					size_t differing = 0;
					unsigned worst = 0;
					unsigned channel_diff[4] = {};
					for (uint32_t y = 0; y < height; y++)
					{
						const uint8_t * vector_out = dst + (size_t)y * dst_row_pitch;
						const uint8_t * scalar_out = reference.data() + (size_t)y * dst_row_pitch;
						for (uint32_t i = 0; i < vector_width * 4; i++)
						{
							const int delta = int(vector_out[i]) - int(scalar_out[i]);
							const int magnitude = delta < 0 ? -delta : delta;
							if (magnitude != 0)
							{
								differing++;
								channel_diff[i & 3]++;
								if (unsigned(magnitude) > worst)
									worst = unsigned(magnitude);
							}
						}
					}

					// The question is layout, not bit pattern: reading the wrong plane or
					// stride moves a channel by tens. Staying scalar costs three times the
					// frame rate (measured 78-117 ms per 832x896 frame against 4-8 ms), so
					// only a mismatch that large may demote the vector path.
					if (worst > 1)
					{
						spdlog::warn("NEON colour conversion differs from scalar by up to {} on {} of {} bytes (B {} G {} R {} A {}), staying scalar",
						             worst,
						             differing,
						             size_t(vector_width) * height * 4,
						             channel_diff[0],
						             channel_diff[1],
						             channel_diff[2],
						             channel_diff[3]);
						neon_ok = false;
						for (uint32_t y = 0; y < height; y++)
							scalar_row(dst + (size_t)y * dst_row_pitch, y, 0);
					}
					else
						spdlog::info("NEON colour conversion matches scalar within {} on {} of {} bytes ({} pixels)",
						             worst,
						             differing,
						             size_t(vector_width) * height * 4,
						             size_t(vector_width) * height);

					reference.clear();
					reference.shrink_to_fit();
				}

				if (vector_width != 0 && neon_ok)
				{
					// Only the pixels a multiple of eight leaves over, per row.
					for (uint32_t y = 0; y < height; y++)
						scalar_row(dst + (size_t)y * dst_row_pitch, y, vector_width);
					break;
				}
#endif
				for (uint32_t y = 0; y < height; y++)
					scalar_row(dst + (size_t)y * dst_row_pitch, y, 0);
				break;
			}
			default: {
				// RGBA
				const uint8_t * rgba = src.plane[0];
				const int row_stride = src.row_stride[0];
				if (not rgba)
					throw std::runtime_error("decoded frame has no readable planes");

				for (uint32_t y = 0; y < height; y++)
					memcpy(dst + (size_t)y * dst_row_pitch, rgba + (size_t)y * row_stride, width * 4);
				break;
			}
		}

		profile_loop_end = std::chrono::steady_clock::now();

		// The memory may be host-cached, so the written rows have to be published
		// before the GPU samples them - vkUnmapMemory used to do this implicitly.
		if (handle->mapped)
		{
			const VkMappedMemoryRange flush_range{
			        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
			        .memory = *handle->memory,
			        .offset = 0,
			        .size = handle->mapped_size,
			};
			if (vkFlushMappedMemoryRanges(*device, 1, &flush_range) != VK_SUCCESS)
				spdlog::warn("Failed to flush decoded frame memory");
		}

		// Where the frame time actually goes, once per 20 frames per decoder thread:
		// at the measured rate of a couple of decoded frames per second a finer sample
		// rate is not needed, and the split between allocating and converting is the
		// only way to tell a slow pixel loop from a driver that serialises on every
		// vkCreateImage.
		thread_local uint64_t map_profile_count = 0;
		if ((map_profile_count++ % 20) == 0)
		{
			const auto profile_end = std::chrono::steady_clock::now();
			spdlog::info("map_hardware_buffer #{}: {} ms to {} (pool {}), {} ms staging copy, {} ms convert, {} ms flush",
			             map_profile_count,
			             std::chrono::duration_cast<std::chrono::milliseconds>(profile_alloc_end - profile_start).count(),
			             profile_reused ? "reuse a pooled image" : "allocate an image",
			             linear_pool.size(),
			             std::chrono::duration_cast<std::chrono::milliseconds>(profile_stage_end - profile_alloc_end).count(),
			             std::chrono::duration_cast<std::chrono::milliseconds>(profile_loop_end - profile_stage_end).count(),
			             std::chrono::duration_cast<std::chrono::milliseconds>(profile_end - profile_loop_end).count());
		}

		return handle;
	}
}

// Surface-less decode (API 25): turn one MediaCodec output buffer into a frame. The
// codec's own buffers are the only frames whose bytes this device's CPU is guaranteed
// to observe, and with no AImage to ask there is nothing to query about the layout, so
// everything here comes from the output geometry published by apply_output_geometry.
void decoder::deliver_output_buffer(int32_t index, const AMediaCodecBufferInfo & info)
{
	// push_data queues presentationTimeUs = frame_index * 10'000 and frame_infos
	// arrives in decode order, so the head of the queue is this frame or an older one.
	const uint64_t frame_index = (uint64_t(info.presentationTimeUs) + 5000) / 10000;

	frame_infos.drop_until([frame_index](auto & x) { return x.feedback.frame_index >= frame_index; });
	auto frame = frame_infos.pop_if([frame_index](auto & x) { return x.feedback.frame_index == frame_index; });
	if (not frame)
	{
		spdlog::warn("No frame info for frame {}, dropping surface-less frame", frame_index);
		return;
	}

	size_t buffer_size = 0;
	uint8_t * base = AMediaCodec_getOutputBuffer(media_codec.get(), index, &buffer_size);
	if (base == nullptr or buffer_size == 0)
		throw std::runtime_error("AMediaCodec_getOutputBuffer gave no bytes");

	const uint32_t stride = out_stride != 0 ? out_stride : stream_width;
	const uint32_t slice = out_slice_height != 0 ? out_slice_height : stream_height;
	const size_t luma_size = size_t(stride) * slice;
	if (luma_size > buffer_size)
		throw std::runtime_error("output buffer is smaller than its reported geometry");

	image_source src;
	src.format = AIMAGE_FORMAT_YUV_420_888; // the only layout the conversion implements
	src.width = int32_t(stream_width);
	src.height = int32_t(stream_height);

	const size_t luma_offset = size_t(out_crop_top) * stride + out_crop_left;
	if (luma_offset >= buffer_size)
		throw std::runtime_error("crop lies outside the output buffer");
	src.plane[0] = base + luma_offset;
	src.row_stride[0] = int(stride);
	src.plane_length[0] = int(buffer_size - luma_offset);

	// NV12 is what was asked for and what these codecs answer with; planar is handled
	// too. Anything else is treated as semi-planar, and the raw plane dump settles
	// that question rather than another hour going green.
	const bool planar = out_color_format == 0x13; // COLOR_FormatYUV420Planar
	const size_t chroma_size = planar ? luma_size / 4 : luma_size / 2;
	const size_t chroma_bytes = planar ? 2 * chroma_size : chroma_size;
	const size_t chroma_offset = luma_size + size_t(out_crop_top / 2) * stride + out_crop_left / (planar ? 2 : 1);
	if (chroma_offset + chroma_bytes > buffer_size)
		throw std::runtime_error("chroma lies outside the output buffer");
	src.plane[1] = base + chroma_offset;
	// A planar chroma plane holds width/2 samples per row, so its row stride is half
	// the luma stride. Borrowing the luma stride here read U with double spacing and
	// staged 147456 bytes for a 73728-byte plane, which swallowed the whole V plane
	// into the U copy: the log showed 294912 + 147456 + 73728 bytes staged for a
	// 442368-byte frame.
	src.row_stride[1] = int(planar ? stride / 2 : stride);
	src.pixel_stride[1] = planar ? 1 : 2;
	src.plane_length[1] = int(buffer_size - chroma_offset);
	// Semi-planar is one interleaved UV plane: plane 2 is its second byte, which the
	// conversion derives from plane 1 anyway.
	src.plane[2] = planar ? src.plane[1] + chroma_size : src.plane[1] + 1;
	src.row_stride[2] = src.row_stride[1];
	src.pixel_stride[2] = src.pixel_stride[1];
	src.plane_length[2] = int(buffer_size - size_t(src.plane[2] - base));

	// The reader path's profile line, same shape: how far apart the frames arrive and
	// what mapping plus converting costs, once per 60 frames per stream.
	thread_local std::chrono::steady_clock::time_point previous;
	thread_local uint64_t profile_count = 0;
	const auto entered = std::chrono::steady_clock::now();
	const long gap_us = previous.time_since_epoch().count() == 0
	                            ? 0
	                            : std::chrono::duration_cast<std::chrono::microseconds>(entered - previous).count();
	previous = entered;

	auto vk_data = map_hardware_buffer(src);

	const long work_us = std::chrono::duration_cast<std::chrono::microseconds>(
	                             std::chrono::steady_clock::now() - entered)
	                             .count();
	if ((profile_count++ % 60) == 0)
		spdlog::info("Surface-less frame profile #{}: {} ms since the previous frame, {} ms to map and convert",
		             profile_count,
		             gap_us / 1000,
		             work_us / 1000);

	// Nothing outlives the copy: the frame was read into a Vulkan image of our own, so
	// the codec buffer goes back as soon as this function returns.
	auto handle = std::make_shared<android_blit_handle>(
	        frame->feedback,
	        frame->view_info,
	        *vk_data->image_view,
	        *vk_data->vimage,
	        vk_data->extent,
	        vk_data->layout,
	        std::move(vk_data),
	        std::shared_ptr<AImageReader>{},
	        AImage_ptr{});

	if (auto scene = weak_scene.lock())
		scene->push_blit_handle(accumulator, std::move(handle));

	// The blit handle copied the feedback and reports it when the frame's fence
	// signals, so this path has nothing left to return.
	frame.reset();
}

void decoder::on_media_error(AMediaCodec *, void * userdata, media_status_t error, int32_t actionCode, const char * detail)
{
	spdlog::warn("Mediacodec error: {}", detail);

	if (error == AMEDIA_ERROR_MALFORMED)
	{
		// Send an empty feedback packet, encoder will know we are lost
		auto self = (decoder *)userdata;
		if (auto scene = self->weak_scene.lock())
			scene->send_feedback(
			        wivrn::from_headset::feedback{
			                .stream_index = self->stream_index});
	}
}
// The geometry is read by deliver_output_buffer on the job thread, so it has to be
// published there too. Recording it wherever the codec signals it (the async callback
// thread, or the pump loop on API < 28) lets a frame allocated with one stride be
// converted with the next one's, and the copy then runs off the end of the output
// mapping: that is the SIGSEGV in memcpy on thread "decoder-0" that appeared the moment
// the job thread stopped being preempted into lockstep with the pump. The
// AMediaFormat itself is only valid during the callback, so its values are read here and
// carried to the job as plain data.
void decoder::schedule_media_format_changed(AMediaCodec *, void * userdata, AMediaFormat * format)
{
	auto self = (decoder *)userdata;
	if (format == nullptr)
	{
		spdlog::info("Mediacodec format changed");
		return;
	}

	output_geometry g;
	g.coded_width = self->stream_width;
	g.coded_height = self->stream_height;
	int32_t value = 0;
	if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_STRIDE, &value))
		g.stride = uint32_t(value);
	// The NDK either marks these keys API 28 (slice-height) or never names them at all
	// (the crop), yet a MediaFormat key is only a string and these are the names
	// MediaFormat itself uses, so ask for them directly.
	if (AMediaFormat_getInt32(format, "slice-height", &value))
		g.slice_height = uint32_t(value);
	if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, &value))
		g.color_format = value;
	if (AMediaFormat_getInt32(format, "crop-left", &value))
		g.crop_left = value;
	if (AMediaFormat_getInt32(format, "crop-top", &value))
		g.crop_top = value;
	if (AMediaFormat_getInt32(format, "crop-right", &value))
		g.crop_right = value + 1;
	if (AMediaFormat_getInt32(format, "crop-bottom", &value))
		g.crop_bottom = value + 1;

	self->jobs.push([self, g]() {
		self->apply_output_geometry(g);
		return false;
	});
}

void decoder::apply_output_geometry(output_geometry g)
{
	if (not surfaceless_decode)
	{
		spdlog::info("Mediacodec format changed");
		return;
	}

	out_stride = g.stride;
	out_slice_height = g.slice_height;
	out_color_format = g.color_format;
	out_crop_left = g.crop_left;
	out_crop_top = g.crop_top;
	// The stride and colour format are the two numbers the conversion cannot survive
	// without, and on a tiled answer no amount of pointer arithmetic fixes the
	// picture, so they belong in the log rather than in a hexdump afterwards.
	spdlog::info(
	        "surface-less output format: coded {}x{} stride {} slice {} crop [{},{},{},{}] color {:#x}",
	        g.coded_width,
	        g.coded_height,
	        g.stride,
	        g.slice_height,
	        g.crop_left,
	        g.crop_top,
	        g.crop_right,
	        g.crop_bottom,
	        uint32_t(g.color_format));
}
void decoder::on_media_input_available(AMediaCodec * media_codec, void * userdata, int32_t index)
{
	auto self = (decoder *)userdata;
	size_t size;
	uint8_t * buffer = AMediaCodec_getInputBuffer(media_codec, index, &size);
	self->input_buffers.push({
	        .idx = index,
	        .capacity = size,
	        .data = buffer,
	});
}
void decoder::on_media_output_available(AMediaCodec * media_codec, void * userdata, int32_t index, AMediaCodecBufferInfo * bufferInfo)
{
	auto self = (decoder *)userdata;
	const AMediaCodecBufferInfo info = bufferInfo != nullptr ? *bufferInfo : AMediaCodecBufferInfo{};
	self->queue_output_buffer(media_codec, index, info);
}

void decoder::queue_output_buffer(AMediaCodec * codec, int32_t index, const AMediaCodecBufferInfo & info)
{
	jobs.push([this, codec, index, info]() {
		// Surface-less: these bytes are the frame, so they are read here and the buffer
		// goes back unrendered - there is no surface to render to. With a surface the
		// release itself is what pushes the frame into the ImageReader.
		if (surfaceless_decode and info.size != 0)
		{
			try
			{
				deliver_output_buffer(index, info);
			}
			catch (const std::exception & e)
			{
				static std::atomic<uint64_t> drops{0};
				const uint64_t count = ++drops;
				if ((count % 60) == 1)
					spdlog::warn("Dropped surface-less frame ({} so far): {}", count, e.what());
			}
		}
		auto status = AMediaCodec_releaseOutputBuffer(codec, index, not surfaceless_decode and info.size != 0);
		if (status != AMEDIA_OK)
			spdlog::error("AMediaCodec_releaseOutputBuffer: MediaCodec error {}({})",
			              int(status),
			              std::string(magic_enum::enum_name(status)).c_str());
		return false;
	});
}

static bool hardware_accelerated(AMediaCodec * media_codec, const char * mime_type)
{
#if __ANDROID_API__ >= 28
	char * name = nullptr;
	check(AMediaCodec_getName(media_codec, &name), "AMediaCodec_getName");
	auto release = [&]() {
		AMediaCodec_releaseName(media_codec, name);
	};
	for (const char * prefix: {
	             "OMX.google",
	             "c2.android",
	     })
	{
		if (std::string_view(name).starts_with(prefix))
		{
			release();
			return false;
		}
	}
	release();
	return true;
#else
	// AMediaCodec_getName is API 28+ and MediaCodecList.getCodecInfoForType is API 29+.
	// Enumerate the codec list (all API 21+) and match the implementation name the same
	// way as above, so a missing method cannot abort the process on old devices.
	auto codec_list = jni::new_object<"android/media/MediaCodecList">(jni::Int{1 /* MediaCodecList.ALL_CODECS */});
	auto codec_infos = codec_list.call<jni::array<jni::object<"android/media/MediaCodecInfo">>>("getCodecInfos");
	for (size_t i = 0; i < codec_infos.size(); ++i)
	{
		auto info = codec_infos[i];
		if (not info || info.call<jni::Bool>("isEncoder"))
			continue;

		auto types = info.call<jni::array<jni::string>>("getSupportedTypes");
		bool matches = false;
		for (size_t t = 0; t < types.size(); ++t)
		{
			std::string type = types[t];
			if (type == mime_type)
			{
				matches = true;
				break;
			}
		}
		if (not matches)
			continue;

		std::string name = info.call<jni::string>("getName");
		for (const char * prefix: {
		             "OMX.google",
		             "c2.android",
		     })
			if (std::string_view(name).starts_with(prefix))
				return false;
		return true;
	}

	spdlog::warn("MediaCodecList has no decoder for {}", mime_type);
	return false;
#endif
}

void decoder::supported_codecs(std::vector<wivrn::video_codec> & result)
{
	// Make sure we update this code when codecs are changed
	static_assert(magic_enum::enum_count<wivrn::video_codec>() == 4);

	// In order or preference, from preferred to least preferred
	for (auto codec: {
	             wivrn::video_codec::av1,
	             wivrn::video_codec::h265,
	             wivrn::video_codec::h264,
	     })
	{
		AMediaCodec_ptr media_codec(AMediaCodec_createDecoderByType(mime(codec)));

		bool supported = media_codec and hardware_accelerated(media_codec.get(), mime(codec));
		if (supported)
			result.push_back(codec);

		spdlog::info("video codec {}: {}supported", magic_enum::enum_name(codec), supported ? "" : "NOT ");
	}
}

} // namespace wivrn::android
