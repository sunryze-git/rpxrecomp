// Native post-fetch rasterization and transform feedback on the captured fixtures.
#include "native_device.h"

using namespace native_probe;

static UniqueShaderModule compile(Device device, shaderc_shader_kind kind, const string &source) {
    static shaderc::Compiler compiler;
    auto code = compiler.CompileGlslToSpv(source, kind, "draw.glsl");
    if (code.GetCompilationStatus() != shaderc_compilation_status_success) throw runtime_error(code.GetErrorMessage());
    return device.createShaderModuleUnique({{}, size_t(code.cend() - code.cbegin()) * 4, code.cbegin()});
}

int main(int argc, char **argv) try {
    if (argc != 3) throw runtime_error("usage: native_draws JOBS OUTPUT_DIRECTORY");
    ifstream jobs(argv[1]);
    if (!jobs) throw runtime_error("cannot open jobs");
    Context context(true);
    auto &[instance, gpu, device, queue, pool, cmd] = context;
    auto bind = reinterpret_cast<PFN_vkCmdBindTransformFeedbackBuffersEXT>(
        device->getProcAddr("vkCmdBindTransformFeedbackBuffersEXT"));
    auto begin =
        reinterpret_cast<PFN_vkCmdBeginTransformFeedbackEXT>(device->getProcAddr("vkCmdBeginTransformFeedbackEXT"));
    auto end = reinterpret_cast<PFN_vkCmdEndTransformFeedbackEXT>(device->getProcAddr("vkCmdEndTransformFeedbackEXT"));
    if (!bind || !begin || !end) throw runtime_error("transform feedback unavailable");
    constexpr auto fmt = Format::eR32G32B32A32Uint;
    constexpr auto color = ImageAspectFlagBits::eColor;
    constexpr Extent3D extent(32, 32, 1);
    constexpr Rect2D area({0, 0}, {32, 32});
    constexpr ImageSubresourceRange range(color, 0, 1, 0, 1);
    constexpr auto attachment = ImageLayout::eColorAttachmentOptimal;
    constexpr auto transfer = ImageLayout::eTransferSrcOptimal;
    UniqueDeviceMemory memory;
    auto image = device->createImageUnique({{},
                                            ImageType::e2D,
                                            fmt,
                                            extent,
                                            1,
                                            1,
                                            SampleCountFlagBits::e1,
                                            ImageTiling::eOptimal,
                                            ImageUsageFlagBits::eTransferSrc | ImageUsageFlagBits::eColorAttachment});
    auto req = device->getImageMemoryRequirements(*image);
    memory = device->allocateMemoryUnique({req.size, memory_type(gpu, req, {})});
    device->bindImageMemory(*image, *memory, 0);
    auto view = device->createImageViewUnique({{}, *image, ImageViewType::e2D, fmt, {}, range});
    auto layout = device->createPipelineLayoutUnique({});
    auto fs = compile(*device, shaderc_fragment_shader, R"(#version 450
layout(location=0) flat in uvec4 value;
layout(location=0) out uvec4 pixel;
void main(){pixel=value;})");
    constexpr size_t capacity = 131072;
    BufferStorage source(*device, gpu, capacity, BufferUsageFlagBits::eVertexBuffer);
    BufferStorage indices(*device, gpu, capacity, BufferUsageFlagBits::eIndexBuffer);
    BufferStorage result(*device, gpu, capacity,
                         BufferUsageFlagBits::eTransformFeedbackBufferEXT | BufferUsageFlagBits::eTransferDst);
    BufferStorage counter(*device, gpu, 4, BufferUsageFlagBits::eTransformFeedbackCounterBufferEXT);
    string id, kind;
    uint32_t stride, count, index_bytes, size;
    while (jobs >> id >> kind >> stride >> count >> index_bytes >> size) {
        bool capture = kind == "xfb";
        if (size > capacity || !size || !stride || stride > 48 || stride % 16 || count > capacity / stride ||
            (index_bytes && index_bytes != 2 && index_bytes != 4))
            throw runtime_error("invalid draw size");
        ifstream input(id + ".bin", ios::binary | ios::ate);
        auto bytes = input.tellg();
        if (bytes <= 0 || bytes > streamoff(capacity)) throw runtime_error("bad vertex data");
        input.seekg(0);
        if (!input.read(static_cast<char *>(source.data), bytes)) throw runtime_error("short vertex data");
        if (index_bytes &&
            !ifstream(id + ".idx", ios::binary).read(static_cast<char *>(indices.data), index_bytes * count))
            throw runtime_error("short index data");
        ifstream glsl(id + ".vert");
        auto vs = compile(*device, shaderc_vertex_shader, string(istreambuf_iterator<char>(glsl), {}));
        PipelineShaderStageCreateInfo stages[] = {{{}, ShaderStageFlagBits::eVertex, *vs, "main"},
                                                  {{}, ShaderStageFlagBits::eFragment, *fs, "main"}};
        VertexInputBindingDescription binding(0, stride);
        vector<VertexInputAttributeDescription> attrs;
        for (uint32_t k = 0; k < stride / 16; ++k)
            attrs.emplace_back(k, 0, capture || (kind == "param" && k) ? fmt : Format::eR32G32B32A32Sfloat, k * 16);
        PipelineVertexInputStateCreateInfo vi({}, binding, attrs);
        PipelineInputAssemblyStateCreateInfo ia({}, capture || kind == "point" ? PrimitiveTopology::ePointList
                                                                               : PrimitiveTopology::eTriangleStrip);
        Viewport viewport(0, 32, 32, -32, 0, 1);
        PipelineViewportStateCreateInfo vp({}, viewport, area);
        PipelineRasterizationProvokingVertexStateCreateInfoEXT provoking(ProvokingVertexModeEXT::eLastVertex);
        PipelineRasterizationStateCreateInfo rs;
        rs.rasterizerDiscardEnable = capture;
        if (!capture) rs.pNext = &provoking;
        rs.lineWidth = 1;
        PipelineMultisampleStateCreateInfo ms;
        PipelineColorBlendAttachmentState mask;
        mask.colorWriteMask = ColorComponentFlags(15);
        PipelineColorBlendStateCreateInfo blend;
        blend.setAttachments(mask);
        PipelineRenderingCreateInfo rendering;
        if (!capture) rendering.setColorAttachmentFormats(fmt);
        GraphicsPipelineCreateInfo ci;
        ci.setStageCount(capture ? 1 : 2)
            .setPStages(stages)
            .setPVertexInputState(&vi)
            .setPInputAssemblyState(&ia)
            .setPViewportState(&vp)
            .setPRasterizationState(&rs)
            .setPMultisampleState(&ms)
            .setPColorBlendState(&blend)
            .setLayout(*layout)
            .setPNext(&rendering);
        auto pipe = device->createGraphicsPipelineUnique({}, ci).value;
        memset(result.data, 0xcd, capacity);
        memset(counter.data, 0, 4);
        cmd.begin(CommandBufferBeginInfo{});
        ImageMemoryBarrier barrier({}, AccessFlagBits::eColorAttachmentWrite, ImageLayout::eUndefined, attachment,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, *image, range);
        RenderingInfo render({}, area, 1);
        RenderingAttachmentInfo target(*view, attachment);
        if (!capture) {
            cmd.pipelineBarrier(PipelineStageFlagBits::eTopOfPipe, PipelineStageFlagBits::eColorAttachmentOutput, {},
                                {}, {}, barrier);
            array<uint32_t, 4> fill;
            fill.fill(0xcdcdcdcd);
            target.setLoadOp(AttachmentLoadOp::eClear)
                .setStoreOp(AttachmentStoreOp::eStore)
                .setClearValue(ClearColorValue(fill));
            render.setColorAttachments(target);
        }
        cmd.beginRendering(render);
        cmd.bindPipeline(PipelineBindPoint::eGraphics, *pipe);
        cmd.bindVertexBuffers(0, *source.buffer, DeviceSize(0));
        VkBuffer dst = *result.buffer, saved = *counter.buffer;
        VkDeviceSize offset = 0, length = size;
        if (capture) {
            bind(cmd, 0, 1, &dst, &offset, &length);
            begin(cmd, 0, 0, nullptr, nullptr);
        }
        if (index_bytes) {
            cmd.bindIndexBuffer(*indices.buffer, 0, index_bytes == 2 ? IndexType::eUint16 : IndexType::eUint32);
            cmd.drawIndexed(count, 1, 0, 0, 0);
        } else cmd.draw(count, 1, 0, 0);
        if (capture) end(cmd, 0, 1, &saved, &offset);
        cmd.endRendering();
        if (!capture) {
            barrier.setOldLayout(attachment)
                .setNewLayout(transfer)
                .setSrcAccessMask(AccessFlagBits::eColorAttachmentWrite)
                .setDstAccessMask(AccessFlagBits::eTransferRead);
            cmd.pipelineBarrier(PipelineStageFlagBits::eColorAttachmentOutput, PipelineStageFlagBits::eTransfer, {}, {},
                                {}, barrier);
            cmd.copyImageToBuffer(*image, transfer, *result.buffer,
                                  BufferImageCopy(0, 0, 0, {color, 0, 0, 1}, {}, extent));
        }
        MemoryBarrier bar(AccessFlagBits::eMemoryWrite, AccessFlagBits::eHostRead);
        cmd.pipelineBarrier(PipelineStageFlagBits::eAllCommands, PipelineStageFlagBits::eHost, {}, bar, {}, {});
        cmd.end();
        queue.submit(SubmitInfo().setCommandBuffers(cmd));
        queue.waitIdle();
        ofstream file(string(argv[2]) + "/" + id, ios::binary);
        file.write(static_cast<char *>(result.data), size);
        if (capture) file.write(static_cast<char *>(counter.data), 4);
        if (!file) throw runtime_error("write failed");
    }
    if (!jobs.eof()) throw runtime_error("malformed job");
    return 0;
} catch (const exception &e) {
    cerr << e.what() << '\n';
    return 1;
}
