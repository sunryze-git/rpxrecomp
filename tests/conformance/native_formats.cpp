// Standalone Vulkan probe. Feed unchanged bytes through vertex input or a sampled image.
#include "native_device.h"

using namespace native_probe;

static UniqueShaderModule shader(Device device, const string &kind, const string &type) {
    string prefix = type == "uint" ? "u" : type == "sint" ? "i" : "";
    string source = "#version 450\nlayout(binding=0,std430) writeonly buffer Output { uvec4 result[]; };\n";
    if (kind == "vertex") {
        source += "layout(location=0) in " + prefix + "vec4 value;\nvoid main(){";
    } else {
        source += "layout(binding=1) uniform " + prefix +
                  "sampler2D img;\n"
                  "layout(push_constant) uniform Grid { int width; };\n"
                  "void main(){ ivec2 p=ivec2(gl_VertexIndex%width,gl_VertexIndex/width); " +
                  prefix + "vec4 value=";
        if (kind == "load") source += "texelFetch(img,p,0);";
        else
            source += "textureLod(img,(vec2(p)+" + string(kind == "linear" ? "vec2(1,0.75)" : "vec2(0.5)") +
                      ")/vec2(textureSize(img,0)),0);";
    }
    source += "result[gl_VertexIndex]=" + string(prefix.empty() ? "floatBitsToUint" : "uvec4") +
              "(value); gl_Position=vec4(0,0,0,1); gl_PointSize=1; }";
    shaderc::Compiler compiler;
    auto code = compiler.CompileGlslToSpv(source, shaderc_vertex_shader, "native.vert");
    if (code.GetCompilationStatus() != shaderc_compilation_status_success) throw runtime_error(code.GetErrorMessage());
    return device.createShaderModuleUnique({{}, size_t(code.cend() - code.cbegin()) * 4, code.cbegin()});
}

static UniquePipeline pipeline(Device device, PipelineLayout layout, ShaderModule module, Format format) {
    PipelineShaderStageCreateInfo stage({}, ShaderStageFlagBits::eVertex, module, "main");
    VertexInputBindingDescription binding(0, 16);
    VertexInputAttributeDescription attr(0, 0, format, 0);
    PipelineVertexInputStateCreateInfo vi;
    if (format != Format::eUndefined) vi.setVertexBindingDescriptions(binding).setVertexAttributeDescriptions(attr);
    PipelineInputAssemblyStateCreateInfo ia({}, PrimitiveTopology::ePointList);
    PipelineRasterizationStateCreateInfo rs;
    rs.rasterizerDiscardEnable = true;
    rs.lineWidth = 1;
    PipelineRenderingCreateInfo rendering;
    GraphicsPipelineCreateInfo ci;
    ci.setStages(stage)
        .setPVertexInputState(&vi)
        .setPInputAssemblyState(&ia)
        .setPRasterizationState(&rs)
        .setLayout(layout)
        .setPNext(&rendering);
    return device.createGraphicsPipelineUnique({}, ci).value;
}

int main(int argc, char **argv) try {
    if (argc != 3) throw runtime_error("usage: native_formats JOBS OUTPUT_DIRECTORY");
    ifstream jobs(argv[1]);
    if (!jobs) throw runtime_error("cannot open jobs");
    Context context(false);
    auto &[instance, gpu, device, queue, pool, cmd] = context;
    constexpr size_t capacity = 4 << 20;
    BufferStorage src(*device, gpu, capacity, BufferUsageFlagBits::eVertexBuffer | BufferUsageFlagBits::eTransferSrc);
    BufferStorage dst(*device, gpu, capacity, BufferUsageFlagBits::eStorageBuffer);
    constexpr auto vs = ShaderStageFlagBits::eVertex;
    DescriptorSetLayoutBinding bindings[] = {{0, DescriptorType::eStorageBuffer, 1, vs},
                                             {1, DescriptorType::eCombinedImageSampler, 1, vs}};
    auto set_layout = device->createDescriptorSetLayoutUnique({{}, bindings});
    PushConstantRange push(vs, 0, 4);
    auto layout = device->createPipelineLayoutUnique({{}, *set_layout, push});
    DescriptorPoolSize sizes[] = {{DescriptorType::eStorageBuffer, 1}, {DescriptorType::eCombinedImageSampler, 1}};
    auto descriptors = device->createDescriptorPoolUnique({{}, 1, sizes});
    auto set = device->allocateDescriptorSets({*descriptors, *set_layout}).front();
    DescriptorBufferInfo output(*dst.buffer, 0, capacity);
    device->updateDescriptorSets(WriteDescriptorSet(set, 0, 0, 1, DescriptorType::eStorageBuffer, nullptr, &output),
                                 {});
    map<string, UniqueShaderModule> modules;
    map<pair<string, Format>, UniquePipeline> pipelines;
    string id, file, kind, type, swizzle;
    uint32_t format, width, height, x, y;
    while (jobs >> id >> file >> kind >> type >> format >> width >> height >> x >> y >> swizzle) {
        auto fmt = Format(format);
        auto props = gpu.getFormatProperties(fmt);
        bool vertex = kind == "vertex";
        auto needed = FormatFeatureFlagBits::eSampledImage | FormatFeatureFlagBits::eTransferDst;
        if (kind == "linear") needed |= FormatFeatureFlagBits::eSampledImageFilterLinear;
        if (vertex ? !(props.bufferFeatures & FormatFeatureFlagBits::eVertexBuffer)
                   : (props.optimalTilingFeatures & needed) != needed) {
            cout << id << " unsupported\n";
            continue;
        }
        auto key = kind + type;
        auto &module = modules[key];
        if (!module) module = shader(*device, kind, type);
        Format attribute = vertex ? fmt : Format::eUndefined;
        auto &pipe = pipelines[{key, attribute}];
        if (!pipe) pipe = pipeline(*device, *layout, *module, attribute);
        ifstream input(file, ios::binary | ios::ate);
        if (!input || input.tellg() <= 0 || input.tellg() > streamoff(capacity) || !x || !y ||
            uint64_t(x) * y > capacity / 16 || swizzle.size() != 4)
            throw runtime_error("invalid input for " + id);
        auto bytes = input.tellg();
        input.seekg(0);
        if (!input.read(static_cast<char *>(src.data), bytes)) throw runtime_error("short read");
        memset(dst.data, 0xcd, x * y * 16);
        UniqueDeviceMemory memory;
        UniqueImage image;
        UniqueImageView view;
        UniqueSampler sampler;
        cmd.begin(CommandBufferBeginInfo{});
        if (vertex) {
            if (bytes != streamoff(x * y * 16)) throw runtime_error("invalid vertex stride");
            cmd.bindVertexBuffers(0, *src.buffer, DeviceSize(0));
        } else {
            ImageCreateInfo ci({}, ImageType::e2D, fmt, {width, height, 1}, 1, 1, SampleCountFlagBits::e1,
                               ImageTiling::eOptimal, ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled);
            image = device->createImageUnique(ci);
            auto req = device->getImageMemoryRequirements(*image);
            memory = device->allocateMemoryUnique({req.size, memory_type(gpu, req, {})});
            device->bindImageMemory(*image, *memory, 0);
            constexpr auto color = ImageAspectFlagBits::eColor;
            ImageSubresourceRange range(color, 0, 1, 0, 1);
            auto sel = [&](int i) { return ComponentSwizzle(swizzle[i] - '0'); };
            view = device->createImageViewUnique(
                {{}, *image, ImageViewType::e2D, fmt, {sel(0), sel(1), sel(2), sel(3)}, range});
            SamplerCreateInfo si;
            si.magFilter = si.minFilter = kind == "linear" ? Filter::eLinear : Filter::eNearest;
            si.addressModeU = si.addressModeV = si.addressModeW = SamplerAddressMode::eClampToEdge;
            sampler = device->createSamplerUnique(si);
            constexpr auto transfer = ImageLayout::eTransferDstOptimal;
            constexpr auto sampled = ImageLayout::eShaderReadOnlyOptimal;
            ImageMemoryBarrier barrier({}, AccessFlagBits::eTransferWrite, ImageLayout::eUndefined, transfer,
                                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, *image, range);
            cmd.pipelineBarrier(PipelineStageFlagBits::eTopOfPipe, PipelineStageFlagBits::eTransfer, {}, {}, {},
                                barrier);
            BufferImageCopy copy(0, 0, 0, {color, 0, 0, 1}, {}, ci.extent);
            cmd.copyBufferToImage(*src.buffer, *image, transfer, copy);
            barrier.setOldLayout(transfer)
                .setNewLayout(sampled)
                .setSrcAccessMask(AccessFlagBits::eTransferWrite)
                .setDstAccessMask(AccessFlagBits::eShaderRead);
            cmd.pipelineBarrier(PipelineStageFlagBits::eTransfer, PipelineStageFlagBits::eVertexShader, {}, {}, {},
                                barrier);
            DescriptorImageInfo descriptor(*sampler, *view, sampled);
            device->updateDescriptorSets(
                WriteDescriptorSet(set, 1, 0, 1, DescriptorType::eCombinedImageSampler, &descriptor), {});
        }
        cmd.beginRendering(RenderingInfo({}, {{0, 0}, {1, 1}}, 1));
        cmd.bindPipeline(PipelineBindPoint::eGraphics, *pipe);
        cmd.bindDescriptorSets(PipelineBindPoint::eGraphics, *layout, 0, set, {});
        cmd.pushConstants(*layout, vs, 0, 4, &x);
        cmd.draw(x * y, 1, 0, 0);
        cmd.endRendering();
        MemoryBarrier bar(AccessFlagBits::eShaderWrite, AccessFlagBits::eHostRead);
        cmd.pipelineBarrier(PipelineStageFlagBits::eVertexShader, PipelineStageFlagBits::eHost, {}, bar, {}, {});
        cmd.end();
        queue.submit(SubmitInfo().setCommandBuffers(cmd));
        queue.waitIdle();
        ofstream result(string(argv[2]) + "/" + id, ios::binary);
        if (!result.write(static_cast<char *>(dst.data), x * y * 16)) throw runtime_error("write failed");
        cout << id << " ok\n";
    }
    if (!jobs.eof()) throw runtime_error("malformed job");
    return 0;
} catch (const exception &e) {
    cerr << e.what() << '\n';
    return 1;
}
