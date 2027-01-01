// SPDX-License-Identifier: MIT
// Included by vulkan-wsi.h after the fixture and chain declarations.
#ifndef WSX_WSI_READBACK_H
#define WSX_WSI_READBACK_H

// Reserve the three existing host markers without repeating a pattern.
static inline unsigned xcb_phase(unsigned frame)
{
    switch (frame) {
    case 0: return 3;
    case 3: return 0;
    case 15: return 4;
    case 4: return 15;
    case 31: return 5;
    case 5: return 31;
    default: return frame;
    }
}

// Each stride is coprime to nine. The first two cells identify the
// frame and the remaining cells exercise the complete palette.
static uint32_t sample_color(unsigned frame, unsigned cell)
{
    static const unsigned strides[] = {1, 2, 4, 5};
    CHECK(frame < 32 && cell < 9);
    unsigned index = (frame + strides[frame / 9] * cell) % 9;
    return pattern(0, index % 3, index / 3, 3, 3);
}

static void open_samples(struct fixture *f)
{
    CHECK(f->format == VK_FORMAT_B8G8R8A8_UNORM);
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(f->pixels), .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VK(vkCreateBuffer(f->device, &info, NULL, &f->samples));
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties props;
    vkGetBufferMemoryRequirements(f->device, f->samples, &req);
    vkGetPhysicalDeviceMemoryProperties(f->physical, &props);
    uint32_t type = 0;
    for (; type < props.memoryTypeCount; type++)
        if ((req.memoryTypeBits & (1u << type)) &&
            (props.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
    CHECK(type < props.memoryTypeCount);
    const VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = type};
    VK(vkAllocateMemory(f->device, &alloc, NULL, &f->storage));
    VK(vkBindBufferMemory(f->device, f->samples, f->storage, 0));
}

// Copy only the nine centers of our generated image, before presentation.
static void copy_samples(struct fixture *f, VkImage image, VkExtent2D size, VkImageLayout final)
{
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(f->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy regions[9];
    for (unsigned i = 0; i < 9; ++i) {
        regions[i] = (VkBufferImageCopy){.bufferOffset = 4 * i,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {size.width * (2 * (i % 3) + 1) / 6, size.height * (2 * (i / 3) + 1) / 6, 0},
            .imageExtent = {1, 1, 1}};
    }
    vkCmdCopyImageToBuffer(f->cmd, image, barrier.newLayout, f->samples, 9, regions);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = final;
    const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(f->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 1, &host, 0, NULL, 1, &barrier);
}

static void verify_samples(struct fixture *f, unsigned phase)
{
    void *data;
    VK(vkMapMemory(f->device, f->storage, 0, VK_WHOLE_SIZE, 0, &data));
    const VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = f->storage, .size = VK_WHOLE_SIZE};
    VK(vkInvalidateMappedMemoryRanges(f->device, 1, &range));
    memcpy(f->pixels, data, sizeof(f->pixels));
    vkUnmapMemory(f->device, f->storage);
    for (unsigned i = 0; i < 9; ++i)
        CHECK(f->pixels[i] == sample_color(phase, i));
}
#endif
