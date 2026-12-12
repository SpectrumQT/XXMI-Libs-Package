#include "VkShimInternal.h"
#include <algorithm>

void VkShimRecorder::transition(VkShimResourceState &s, VkImageLayout layout)
{
	if (s.layout == layout)
		return;
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = s.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.oldLayout = s.layout;
	b.newLayout = layout;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = s.image;
	b.subresourceRange = s.range;
	transitions.push_back(b);
	s.layout = layout;
}

void VkShimRecorder::synchronize(const VkShimApi &api, VkCommandBuffer cmd, bool memory)
{
	if (!memory && transitions.empty())
		return;
	VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | (memory ? VK_PIPELINE_STAGE_HOST_BIT : 0),
			0, memory, &b, 0, nullptr, (uint32_t)transitions.size(), transitions.data());
	transitions.clear();
	if (memory) {
		++epoch;
		ordered = true;
	}
}

// A copy can only refer to another resource within the same submission.
// The source must still contain the version read by the original copy.
static bool copied_range(const VkShimResourceState &buffer, UINT64 submitted_pass,
		VkDeviceSize offset, VkDeviceSize bytes, VkDeviceSize &source_offset)
{
	const auto &copy = buffer.copied;
	if (buffer.last_write <= submitted_pass || !copy.source || copy.source->last_write >= buffer.last_write
			|| offset < copy.region.dstOffset || offset + bytes > copy.region.dstOffset + copy.region.size)
		return false;
	source_offset = copy.region.srcOffset + (offset - copy.region.dstOffset);
	return true;
}

void VkShimRecorder::plan(VkShimBatch &batch)
{
	const UINT64 first = pass_number + 1;
	size_t start = 0;
	for (auto &pass : batch.passes) {
		++pass_number;
		const auto uses = std::span(batch.uses).subspan(start, pass.end - start);
		start = pass.end;
		auto *copy = std::get_if<VkShimBufferCopy>(&pass.command);
		// Uploads and game snapshots have no tracked source. Copy-outs have
		// no tracked destination. Other copies declare the read before the write.
		if (copy && !uses.front().write && uses.front().resource) {
			auto &from = uses.front().resource;
			auto &region = copy->region;
			VkDeviceSize offset;
			if (copied_range(*from, submitted_pass, region.srcOffset, region.size, offset)
					&& from->copied.source->buffer != copy->dst) {
				from = from->copied.source;
				copy->src = from->buffer;
				region.srcOffset = offset;
			}
			if (uses.back().write) {
				auto &to = *uses.back().resource;
				if (copied_range(to, submitted_pass, region.dstOffset, region.size, offset)
						&& to.copied.source == from && offset == region.srcOffset) {
					copy->discarded = true;
					continue;
				}
				// Forwarded reads consume the source. Only a complete overwrite
				// can kill the unobserved destination, and only before recording.
				const auto &old = to.copied.region;
				if (to.last_write >= first && to.copied.source && !to.copied.read
						&& region.dstOffset <= old.dstOffset && region.dstOffset + region.size >= old.dstOffset + old.size)
					std::get<VkShimBufferCopy>(batch.passes[to.last_write - first].command).discarded = true;
				from->copied.read = true;
				to.last_write = pass_number;
				to.copied = {from, region};
				continue;
			}
		}
		for (const auto &use : uses) {
			auto *s = use.resource;
			if (!s || s->image)
				continue;
			if (use.write) {
				s->last_write = pass_number;
				s->copied.source = nullptr;
			} else
				s->copied.read = true;
		}
	}
}

void VkShimRecorder::record(const VkShimApi &api, VkCommandBuffer cmd, VkShimBatch &batch)
{
	plan(batch);
	size_t start = 0;
	for (const auto &pass : batch.passes) {
		const auto uses = std::span(batch.uses).subspan(start, pass.end - start);
		start = pass.end;
		const auto *copy = std::get_if<VkShimBufferCopy>(&pass.command);
		if (copy && copy->discarded)
			continue;

		// Resolve conflicts against earlier passes before publishing any of
		// this pass's accesses. Multiple bindings can alias the same resource.
		bool memory = false;
		for (const auto &use : uses) {
			auto *s = use.resource;
			if (!s) {
				memory |= !ordered;
				continue;
			}
			memory |= (use.write ? s->access_epoch : s->write_epoch) == epoch;
			if (s->image)
				transition(*s, use.layout);
		}
		synchronize(api, cmd, memory);
		for (const auto &use : uses) {
			auto *s = use.resource;
			if (!s)
				continue;
			if (s->image && s->access_epoch <= completed_epoch)
				images.push_back(s);
			s->access_epoch = epoch;
			if (use.write)
				s->write_epoch = epoch;
		}

		auto &command = pass.command;
		if (copy) {
			api.CmdCopyBuffer(cmd, copy->src, copy->dst, 1, &copy->region);
		} else if (auto *upload = std::get_if<VkShimImageUpload>(&command)) {
			api.CmdCopyBufferToImage(cmd, upload->src, upload->dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &upload->region);
		} else if (auto *dispatch = std::get_if<VkShimCompute>(&command)) {
			if (pipeline != dispatch->pipeline) {
				pipeline = dispatch->pipeline;
				set = VK_NULL_HANDLE;
				api.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
			}
			auto offsets = std::span(dispatch->offsets, dispatch->offset_count);
			if (set != dispatch->set || !std::equal(offsets.begin(), offsets.end(), bound_offsets)) {
				set = dispatch->set;
				std::copy(offsets.begin(), offsets.end(), bound_offsets);
				api.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dispatch->layout, 0, 1, &set,
						dispatch->offset_count, bound_offsets);
			}
			api.CmdDispatch(cmd, dispatch->x, dispatch->y, dispatch->z);
		} else if (auto *draw = std::get_if<VkShimDrawOrTransfer>(&command)) {
			(*draw)(api, cmd);
		}
	}
	batch.uses.clear();
	batch.passes.clear();
}

void VkShimRecorder::finish(const VkShimApi &api, VkCommandBuffer cmd)
{
	for (auto *s : images)
		transition(*s, s->rest);
	images.clear();
	submitted_pass = pass_number;
	completed_epoch = epoch;
	synchronize(api, cmd, true);
	pipeline = VK_NULL_HANDLE;
	set = VK_NULL_HANDLE;
	ordered = false;
}
