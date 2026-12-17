#include <vulkan/vulkan.hpp>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>
using u32=uint32_t;
extern "C" {
void fixture_init(VkDevice,VkPipelineLayout,VkPipeline,const u32*,size_t);
void fixture_begin(VkCommandBuffer,VkBuffer,void*,size_t,u32,size_t);
void fixture_draw(VkDescriptorSet,u32,u32,int);
void fixture_boundary();
void fixture_bind_counts(u32*,u32*);
u32 fixture_end();
void fixture_release();
}
static VkDevice device;
static VkGraphicsPipelineCreateInfo graphics;
static VkPipelineShaderStageCreateInfo shaderStages[2];
extern "C" VkResult fixture_make_pipeline(VkShaderModule vs,VkPipeline *out) {
    shaderStages[0].module=vs;
    return vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&graphics,nullptr,out);
}
static std::vector<u32> load(const char *path) {
    std::ifstream f(path,std::ios::binary|std::ios::ate); assert(f);
    size_t size=f.tellg();assert(size && size%4==0);f.seekg(0);
    std::vector<u32> data(size/4);f.read((char*)data.data(),size);assert(f);return data;
}
int main(int argc,char**argv) {
    assert(argc==3 || argc==4);
    const bool guest=argc==4;
    const char *setting=std::getenv("PS3RECOMP_VK_SHADOW_INSTANCES");
    const bool featureOff=setting && std::strcmp(setting,"0")==0;
    const char *elide=std::getenv("PS3RECOMP_VK_SHADOW_BIND_ELIDE");
    const bool elision=elide && std::strcmp(elide,"1")==0;
    vk::ApplicationInfo app("Shadow instance depth replay",1,nullptr,0,VK_API_VERSION_1_0);
    auto instance=vk::createInstanceUnique(vk::InstanceCreateInfo({},&app));
    const auto devices=instance->enumeratePhysicalDevices();
    assert(devices.size()==1 && devices[0].getProperties().deviceType==vk::PhysicalDeviceType::eCpu);
    auto phys=devices[0];u32 family=0;
    while(!(phys.getQueueFamilyProperties().at(family).queueFlags&vk::QueueFlagBits::eGraphics)) ++family;
    float priority=1;vk::DeviceQueueCreateInfo qi({},family,1,&priority);
    auto dev=phys.createDeviceUnique(vk::DeviceCreateInfo({},qi));device=*dev;
    auto queue=dev->getQueue(family,0);
    constexpr u32 W=64,H=32,N=72,bytes=W*H*4;
    u32 align=phys.getProperties().limits.minUniformBufferOffsetAlignment;
    auto aligned=[&](u32 x){return (x+align-1)/align*align;};
    u32 vsStride=aligned(8224),ps0=N*vsStride,ps1=ps0+aligned(16),packed=ps1+aligned(16);
    u32 indices=packed+32768,vertices=indices+16,readback=vertices+48,capacity=readback+bytes*4;
    auto memoryType=[&](u32 bits,vk::MemoryPropertyFlags flags){
        auto props=phys.getMemoryProperties();u32 i=0;
        while(i<props.memoryTypeCount && (!(bits&(1u<<i)) || (props.memoryTypes[i].propertyFlags&flags)!=flags))++i;
        assert(i<props.memoryTypeCount);return i;
    };
    vk::UniqueDeviceMemory bufferMem;
    auto buffer=dev->createBufferUnique({{},capacity,vk::BufferUsageFlagBits::eVertexBuffer|vk::BufferUsageFlagBits::eUniformBuffer|vk::BufferUsageFlagBits::eIndexBuffer|vk::BufferUsageFlagBits::eTransferDst});
    auto br=dev->getBufferMemoryRequirements(*buffer);bufferMem=dev->allocateMemoryUnique({br.size,memoryType(br.memoryTypeBits,vk::MemoryPropertyFlagBits::eHostVisible|vk::MemoryPropertyFlagBits::eHostCoherent)});
    dev->bindBufferMemory(*buffer,*bufferMem,0);
    auto data=static_cast<uint8_t*>(dev->mapMemory(*bufferMem,0,capacity));std::memset(data,0,capacity);
    auto row=[&](u32 i,u32 r,std::array<float,4> v){std::memcpy(data+vsStride*i+16*r,v.data(),16);};
    for(u32 i=0;i<N;i++){
        row(i,19,{.65f,.7f,0,0});row(i,23,{(i+1.f)/(N+1),0,0,0});
        row(i,512,{1,1,1,1});row(i,513,{-.95f+.12f*(i%8),-.8f+.1f*(i%4),0,0});
        row(i,101,{.2f,.4f,.6f,1});
    }
    if(guest){
        std::ifstream f(argv[3],std::ios::binary);
        for(u32 i=0;i<N;i++) { f.read((char*)data+vsStride*i,8224); assert(f); }
    }
    const float xyz[]={-80,-65,0,1, 80,-65,0,1, 0,90,0,1};
    std::memcpy(data+vertices,xyz,sizeof(xyz));
    float psValue0=.1f, psValue1=.05f;
    std::memcpy(data+ps0,&psValue0,4);std::memcpy(data+ps1,&psValue1,4);
    u32 tri[]={0,1,2};std::memcpy(data+indices,tri,sizeof(tri));
    vk::UniqueDeviceMemory imageMem;
    vk::ImageCreateInfo ii({},vk::ImageType::e2D,vk::Format::eD32Sfloat,{W,H,1},1,1,vk::SampleCountFlagBits::e1,vk::ImageTiling::eOptimal,vk::ImageUsageFlagBits::eDepthStencilAttachment|vk::ImageUsageFlagBits::eTransferSrc);
    auto image=dev->createImageUnique(ii);auto ir=dev->getImageMemoryRequirements(*image);
    imageMem=dev->allocateMemoryUnique({ir.size,memoryType(ir.memoryTypeBits,{})});dev->bindImageMemory(*image,*imageMem,0);
    auto view=dev->createImageViewUnique({{},*image,vk::ImageViewType::e2D,ii.format,{}, {vk::ImageAspectFlagBits::eDepth,0,1,0,1}});
    vk::AttachmentDescription att({},ii.format,ii.samples,vk::AttachmentLoadOp::eClear,vk::AttachmentStoreOp::eStore,
        vk::AttachmentLoadOp::eDontCare,vk::AttachmentStoreOp::eDontCare,vk::ImageLayout::eUndefined,vk::ImageLayout::eTransferSrcOptimal);
    vk::AttachmentReference depth(0,vk::ImageLayout::eDepthStencilAttachmentOptimal);
    vk::SubpassDescription sub;sub.setPDepthStencilAttachment(&depth);
    vk::RenderPassCreateInfo rpInfo;rpInfo.setAttachments(att).setSubpasses(sub);
    auto rp=dev->createRenderPassUnique(rpInfo);auto fb=dev->createFramebufferUnique({{},*rp,*view,W,H,1});
    std::array<vk::DescriptorSetLayoutBinding,2> bindings={vk::DescriptorSetLayoutBinding(0,vk::DescriptorType::eUniformBufferDynamic,1,vk::ShaderStageFlagBits::eVertex),
        vk::DescriptorSetLayoutBinding(1,vk::DescriptorType::eUniformBufferDynamic,1,vk::ShaderStageFlagBits::eFragment)};
    auto dsl=dev->createDescriptorSetLayoutUnique({{},bindings});auto layout=dev->createPipelineLayoutUnique({{},*dsl});
    vk::DescriptorPoolSize dsSize(vk::DescriptorType::eUniformBufferDynamic,2);
    auto dpool=dev->createDescriptorPoolUnique({{},1,dsSize});auto ds=dev->allocateDescriptorSets({*dpool,*dsl}).at(0);
    vk::DescriptorBufferInfo vi(*buffer,0,8224),fi(*buffer,0,16);
    std::array<vk::WriteDescriptorSet,2> writes={vk::WriteDescriptorSet(ds,0,0,1,bindings[0].descriptorType,nullptr,&vi),vk::WriteDescriptorSet(ds,1,0,1,bindings[1].descriptorType,nullptr,&fi)};
    dev->updateDescriptorSets(writes,{});
    auto words=load(argv[1]),frag=load(argv[2]);auto vs=dev->createShaderModuleUnique({{},words});auto fs=dev->createShaderModuleUnique({{},frag});
    std::array<vk::PipelineShaderStageCreateInfo,2> stages={vk::PipelineShaderStageCreateInfo({},vk::ShaderStageFlagBits::eVertex,*vs,"main"),vk::PipelineShaderStageCreateInfo({},vk::ShaderStageFlagBits::eFragment,*fs,"main")};
    vk::PipelineVertexInputStateCreateInfo vin;
    vk::VertexInputBindingDescription input(0,16,vk::VertexInputRate::eVertex);
    vk::VertexInputAttributeDescription attr(0,0,vk::Format::eR32G32B32A32Sfloat,0);
    if(guest) vin.setVertexBindingDescriptions(input).setVertexAttributeDescriptions(attr);
    vk::PipelineInputAssemblyStateCreateInfo assembly({},vk::PrimitiveTopology::eTriangleList);
    vk::Viewport viewport(0,0,W,H,0,1);vk::Rect2D rect({0,0},{W,H});
    vk::PipelineViewportStateCreateInfo vp({},viewport,rect);
    vk::PipelineRasterizationStateCreateInfo raster;raster.lineWidth=1;
    vk::PipelineMultisampleStateCreateInfo ms;vk::PipelineColorBlendStateCreateInfo color;
    vk::PipelineDepthStencilStateCreateInfo dz({},true,true,vk::CompareOp::eAlways);
    vk::GraphicsPipelineCreateInfo gc;gc.setStages(stages).setPVertexInputState(&vin).setPInputAssemblyState(&assembly).setPViewportState(&vp)
      .setPRasterizationState(&raster).setPMultisampleState(&ms).setPDepthStencilState(&dz).setPColorBlendState(&color).setLayout(*layout).setRenderPass(*rp);
    graphics=gc;shaderStages[0]=stages[0];shaderStages[1]=stages[1];graphics.pStages=shaderStages;
    auto pipe=dev->createGraphicsPipelineUnique({},gc).value;fixture_init(*dev,*layout,*pipe,words.data(),words.size());
    auto pool=dev->createCommandPoolUnique({{},family});u32 actual=0,pipelines=0,descriptors=0;
    for(u32 mode=0;mode<4;mode++){
        auto cmd=dev->allocateCommandBuffers({*pool,vk::CommandBufferLevel::ePrimary,1}).at(0);cmd.begin(vk::CommandBufferBeginInfo{});
        vk::ClearValue clear(vk::ClearDepthStencilValue(1.f,0));
        cmd.beginRenderPass({*rp,*fb,rect,clear},vk::SubpassContents::eInline);
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics,*pipe);cmd.bindIndexBuffer(*buffer,indices,vk::IndexType::eUint32);
        if(guest) cmd.bindVertexBuffers(0,*buffer,vk::DeviceSize(vertices));
        fixture_begin(cmd,*buffer,data,mode==2?packed:indices,align,packed);
        for(u32 k=0;k<N;k++){
            u32 i=mode==3?N-1-k:k, ps=(i>=43&&i<50)?ps1:ps0;
            if(mode==1 || mode==2){
                if(k==18) fixture_boundary();
                fixture_draw(ds,i*vsStride,ps,k!=55);
            }else{
                std::array<u32,2> dyn={i*vsStride,ps};
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,*layout,0,ds,dyn);cmd.drawIndexed(3,1,0,0,0);
            }
        }
        u32 count=fixture_end();
        if (mode==1) {
            actual=count;
            fixture_bind_counts(&pipelines,&descriptors);
            assert(count==(featureOff ? N : 6));
            assert(pipelines==(featureOff ? 1u : elision ? 10u : 11u));
            assert(descriptors==(featureOff ? N : elision ? 13u : 16u));
        }
        if(mode==2)assert(count==N);
        cmd.endRenderPass();
        vk::MemoryBarrier mb(vk::AccessFlagBits::eDepthStencilAttachmentWrite,vk::AccessFlagBits::eTransferRead);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eEarlyFragmentTests|vk::PipelineStageFlagBits::eLateFragmentTests,vk::PipelineStageFlagBits::eTransfer,{},mb,{},{});
        vk::BufferImageCopy copy(readback+mode*bytes,0,0,{vk::ImageAspectFlagBits::eDepth,0,0,1},{0,0,0},{W,H,1});
        cmd.copyImageToBuffer(*image,vk::ImageLayout::eTransferSrcOptimal,*buffer,copy);
        vk::MemoryBarrier host(vk::AccessFlagBits::eTransferWrite,vk::AccessFlagBits::eHostRead);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eHost,{},host,{},{});
        cmd.end();vk::SubmitInfo submit;submit.setCommandBuffers(cmd);queue.submit(submit);queue.waitIdle();dev->freeCommandBuffers(*pool,cmd);
    }
    assert(!std::memcmp(data+readback,data+readback+bytes,bytes));assert(!std::memcmp(data+readback,data+readback+2*bytes,bytes));
    assert(std::memcmp(data+readback,data+readback+3*bytes,bytes));
    fixture_release();dev->unmapMemory(*bufferMem);
    std::printf("%s: %u direct -> %u calls, %u depth bytes identical. Arena fallback matches. Reversed order differs. Pipeline binds %u, descriptor binds %u.\n",phys.getProperties().deviceName.data(),N,actual,bytes,pipelines,descriptors);
}
