// SPDX-License-Identifier: LGPL-2.1-or-later
/* Vulkan without a window: run a compute shader and look at the numbers. */
#include "wintest.h"
#include <math.h>
#include <wine/vulkan.h>

#define COUNT 64

/* made with glslangValidator -V -g0 -x from
 *
 * #version 450
 * #extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
 * layout(local_size_x = 1) in;
 * layout(binding = 0) buffer b { float v[]; };
 * void main() { v[gl_GlobalInvocationID.x] = float(exp2(float16_t(v[gl_GlobalInvocationID.x]))); }
 */
static const uint32_t shader_code[] = {
	0x07230203, 0x00010000, 0x0008000b, 0x00000021, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
	0x00000009, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
	0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00000010,
	0x00060010, 0x00000004, 0x00000011, 0x00000001, 0x00000001, 0x00000001, 0x00040047, 0x00000007,
	0x00000006, 0x00000004, 0x00030047, 0x00000008, 0x00000003, 0x00050048, 0x00000008, 0x00000000,
	0x00000023, 0x00000000, 0x00040047, 0x0000000a, 0x00000021, 0x00000000, 0x00040047, 0x0000000a,
	0x00000022, 0x00000000, 0x00040047, 0x00000010, 0x0000000b, 0x0000001c, 0x00040047, 0x00000020,
	0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016,
	0x00000006, 0x00000020, 0x0003001d, 0x00000007, 0x00000006, 0x0003001e, 0x00000008, 0x00000007,
	0x00040020, 0x00000009, 0x00000002, 0x00000008, 0x0004003b, 0x00000009, 0x0000000a, 0x00000002,
	0x00040015, 0x0000000b, 0x00000020, 0x00000001, 0x0004002b, 0x0000000b, 0x0000000c, 0x00000000,
	0x00040015, 0x0000000d, 0x00000020, 0x00000000, 0x00040017, 0x0000000e, 0x0000000d, 0x00000003,
	0x00040020, 0x0000000f, 0x00000001, 0x0000000e, 0x0004003b, 0x0000000f, 0x00000010, 0x00000001,
	0x0004002b, 0x0000000d, 0x00000011, 0x00000000, 0x00040020, 0x00000012, 0x00000001, 0x0000000d,
	0x00040020, 0x00000017, 0x00000002, 0x00000006, 0x00030016, 0x0000001a, 0x00000010, 0x0004002b,
	0x0000000d, 0x0000001f, 0x00000001, 0x0006002c, 0x0000000e, 0x00000020, 0x0000001f, 0x0000001f,
	0x0000001f, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005,
	0x00050041, 0x00000012, 0x00000013, 0x00000010, 0x00000011, 0x0004003d, 0x0000000d, 0x00000014,
	0x00000013, 0x00050041, 0x00000012, 0x00000015, 0x00000010, 0x00000011, 0x0004003d, 0x0000000d,
	0x00000016, 0x00000015, 0x00060041, 0x00000017, 0x00000018, 0x0000000a, 0x0000000c, 0x00000016,
	0x0004003d, 0x00000006, 0x00000019, 0x00000018, 0x00040073, 0x0000001a, 0x0000001b, 0x00000019,
	0x0006000c, 0x0000001a, 0x0000001c, 0x00000001, 0x0000001d, 0x0000001b, 0x00040073, 0x00000006,
	0x0000001d, 0x0000001c, 0x00060041, 0x00000017, 0x0000001e, 0x0000000a, 0x0000000c, 0x00000014,
	0x0003003e, 0x0000001e, 0x0000001d, 0x000100fd, 0x00010038,
};

static PFN_vkGetInstanceProcAddr get_instance_proc;
static VkInstance instance;

#define FUNC(name) PFN_##name p_##name = (PFN_##name)get_instance_proc(instance, #name)

/* For 16-bit numbers the compiled shaders of llvmpipe call functions of the C library,
 * which they only find when it is visible to everything in the process. */
static void test_math(void)
{
	FUNC(vkEnumeratePhysicalDevices);
	FUNC(vkGetPhysicalDeviceProperties);
	FUNC(vkGetPhysicalDeviceFeatures2);
	FUNC(vkGetPhysicalDeviceQueueFamilyProperties);
	FUNC(vkGetPhysicalDeviceMemoryProperties);
	FUNC(vkCreateDevice);
	FUNC(vkGetDeviceQueue);
	FUNC(vkCreateBuffer);
	FUNC(vkGetBufferMemoryRequirements);
	FUNC(vkAllocateMemory);
	FUNC(vkBindBufferMemory);
	FUNC(vkMapMemory);
	FUNC(vkCreateShaderModule);
	FUNC(vkCreateDescriptorSetLayout);
	FUNC(vkCreatePipelineLayout);
	FUNC(vkCreateComputePipelines);
	FUNC(vkCreateDescriptorPool);
	FUNC(vkAllocateDescriptorSets);
	FUNC(vkUpdateDescriptorSets);
	FUNC(vkCreateCommandPool);
	FUNC(vkAllocateCommandBuffers);
	FUNC(vkBeginCommandBuffer);
	FUNC(vkCmdBindPipeline);
	FUNC(vkCmdBindDescriptorSets);
	FUNC(vkCmdDispatch);
	FUNC(vkEndCommandBuffer);
	FUNC(vkQueueSubmit);
	FUNC(vkQueueWaitIdle);
	float priority = 1, *values = NULL, expected;
	VkPhysicalDeviceShaderFloat16Int8Features float16 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES };
	VkPhysicalDeviceFeatures2 features = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &float16 };
	VkPhysicalDevice gpu;
	VkPhysicalDeviceProperties props;
	VkPhysicalDeviceMemoryProperties memory_props;
	VkQueueFamilyProperties families[16];
	VkDevice device;
	VkQueue queue;
	VkBuffer buffer;
	VkMemoryRequirements reqs;
	VkDeviceMemory memory;
	VkShaderModule shader;
	VkDescriptorSetLayout set_layout;
	VkPipelineLayout layout;
	VkPipeline pipeline;
	VkDescriptorPool pool;
	VkDescriptorSet set;
	VkCommandPool commands;
	VkCommandBuffer cmd;
	uint32_t count = 1, family, type, i, bad = 0;
	VkResult res;

	res = p_vkEnumeratePhysicalDevices(instance, &count, &gpu);
	CHECK((res == VK_SUCCESS || res == VK_INCOMPLETE) && count == 1, "%d, %u devices", res, count);
	if (!count)
		return;
	p_vkGetPhysicalDeviceProperties(gpu, &props);
	printf("     Vulkan %u.%u on %s\n", VK_API_VERSION_MAJOR(props.apiVersion),
	       VK_API_VERSION_MINOR(props.apiVersion), props.deviceName);
	if (props.apiVersion >= VK_API_VERSION_1_2)
		p_vkGetPhysicalDeviceFeatures2(gpu, &features);
	if (!float16.shaderFloat16) {
		printf("SKIP no 16-bit numbers in shaders\n");
		return;
	}

	count = ARRAYSIZE(families);
	p_vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
	for (family = 0; family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT); family++)
		;
	CHECK(family < count, "no queue for compute shaders");
	CHECK(!p_vkCreateDevice(gpu, &(VkDeviceCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features, .queueCreateInfoCount = 1,
		.pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
			.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
			.queueCount = 1, .pQueuePriorities = &priority } }, NULL, &device));
	p_vkGetDeviceQueue(device, family, 0, &queue);

	CHECK(!p_vkCreateBuffer(device, &(VkBufferCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = COUNT * sizeof(float),
		.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT }, NULL, &buffer));
	p_vkGetBufferMemoryRequirements(device, buffer, &reqs);
	p_vkGetPhysicalDeviceMemoryProperties(gpu, &memory_props);
	for (type = 0; type < memory_props.memoryTypeCount; type++)
		if ((reqs.memoryTypeBits & 1 << type) && (memory_props.memoryTypes[type].propertyFlags &
		    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
			break;
	CHECK(!p_vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = reqs.size,
		.memoryTypeIndex = type }, NULL, &memory));
	CHECK(!p_vkBindBufferMemory(device, buffer, memory, 0));
	CHECK(!p_vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void **)&values));
	if (!values)
		return;
	for (i = 0; i < COUNT; i++)
		values[i] = i / 8.0f;

	CHECK(!p_vkCreateShaderModule(device, &(VkShaderModuleCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(shader_code),
		.pCode = shader_code }, NULL, &shader));
	CHECK(!p_vkCreateDescriptorSetLayout(device, &(VkDescriptorSetLayoutCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
		.pBindings = &(VkDescriptorSetLayoutBinding) {
			.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
			.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT } }, NULL, &set_layout));
	CHECK(!p_vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
		.pSetLayouts = &set_layout }, NULL, &layout));
	CHECK(!p_vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
		.stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main" } }, NULL, &pipeline));

	CHECK(!p_vkCreateDescriptorPool(device, &(VkDescriptorPoolCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
		.pPoolSizes = &(VkDescriptorPoolSize) { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } }, NULL, &pool));
	CHECK(!p_vkAllocateDescriptorSets(device, &(VkDescriptorSetAllocateInfo) {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
		.descriptorSetCount = 1, .pSetLayouts = &set_layout }, &set));
	p_vkUpdateDescriptorSets(device, 1, &(VkWriteDescriptorSet) {
		.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
		.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.pBufferInfo = &(VkDescriptorBufferInfo) { buffer, 0, VK_WHOLE_SIZE } }, 0, NULL);

	CHECK(!p_vkCreateCommandPool(device, &(VkCommandPoolCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family }, NULL, &commands));
	CHECK(!p_vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo) {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commands,
		.commandBufferCount = 1 }, &cmd));
	CHECK(!p_vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo) {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
	p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
	p_vkCmdDispatch(cmd, COUNT, 1, 1);
	CHECK(!p_vkEndCommandBuffer(cmd));
	CHECK(!p_vkQueueSubmit(queue, 1, &(VkSubmitInfo) {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd },
		VK_NULL_HANDLE));
	CHECK(!p_vkQueueWaitIdle(queue));

	for (i = 0; i < COUNT; i++) {
		expected = exp2f(i / 8.0f);
		bad += fabsf(values[i] - expected) > expected / 500;
	}
	CHECK(!bad, "%u wrong values, the last is %f instead of %f", bad, values[COUNT - 1], expected);
}

int main(void)
{
	PFN_vkCreateInstance create;
	VkResult res;

	get_instance_proc = (void *)GetProcAddress(LoadLibraryA("vulkan-1.dll"), "vkGetInstanceProcAddr");
	CHECK(get_instance_proc != NULL);
	if (get_instance_proc) {
		create = (PFN_vkCreateInstance)get_instance_proc(NULL, "vkCreateInstance");
		res = create(&(VkInstanceCreateInfo) {
			.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
			.pApplicationInfo = &(VkApplicationInfo) {
				.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
				.apiVersion = VK_API_VERSION_1_2 } }, NULL, &instance);
		CHECK(!res, "%d", res);
		if (!res)
			RUN(test_math);
	}
	return finish("vulkan");
}
