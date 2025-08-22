/* See LICENSE for license details. */
#include <stdarg.h>
#include <stdio.h>

#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#include "GLFW/glfw3.h"
VkResult glfwCreateWindowSurface(VkInstance instance, void *window,
                                 const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface);

#define OUTPUT_FRAME_RATE    60.0f
#define OUTPUT_TIME_SECONDS  10.0f
#define CYCLE_T_UPDATE_SPEED 0.1f
#define BG_CLEAR_COLOUR      (v4){{0.12, 0.1, 0.1, 1}}

global f32 dt_for_frame;

read_only global const char *required_vulkan_extensions[] = {
	"VK_KHR_swapchain",
};

#define vulkan_info(format, ...)  info("[vulkan]  "format, __VA_ARGS__)
#define glslang_info(format, ...) info("[glslang] "format, __VA_ARGS__)
function void
info(const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	vfprintf(stdout, format, ap);
	va_end(ap);
}

function f32
get_frame_time_step(ViewerContext *ctx)
{
	f32 result = 0;
	/* NOTE(rnp): if we are outputting frames do a constant time step */
	if (ctx->output_frames_count > 0) {
		result = 1.0f / (OUTPUT_FRAME_RATE * OUTPUT_TIME_SECONDS * CYCLE_T_UPDATE_SPEED);
	} else {
		f64 now = glfwGetTime();
		result = (f32)(now - ctx->last_time);
		ctx->last_time = (f32)now;
	}
	ctx->do_update |= result != 0;
	return result;
}

function void
key_callback(GLFWwindow *window, s32 key, s32 scancode, s32 action, s32 modifiers)
{
	ViewerContext *ctx = glfwGetWindowUserPointer(window);
	if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS)
		ctx->should_exit = 1;
}

function void
fb_callback(GLFWwindow *w, s32 width, s32 height)
{
	ViewerContext *v = glfwGetWindowUserPointer(w);
	v->vulkan.swap_chain.framebuffer_resize = 1;
	v->window_size = (sv2){{width, height}};
}

function u32
vulkan_shader_kind_to_glslang_shader_kind(u32 kind)
{
	u32 result = ctz_u32(kind);
	return result;
}

#define glslang_log(a, ...) glslang_log_(a, arg_list(str8, __VA_ARGS__))
function void
glslang_log_(Arena arena, str8 *items, uz count)
{
	Stream sb = arena_stream(arena);
	stream_append_str8s_(&sb, items, count);
	str8 log = str8_trim_trailing(stream_to_str8(&sb), '\n');
	glslang_info("%.*s\n", (s32)log.len, log.data);
}

function str8
glsl_to_spirv(OS *os, Arena *arena, u32 kind, str8 shader_text, str8 name)
{
	/* NOTE(rnp): glslang's garbage c interface doesn't expose internal usage of strings with length */
	assert(shader_text.data[shader_text.len] == 0);

	glslang_input_t input = {
		.language                          = GLSLANG_SOURCE_GLSL,
		.stage                             = kind,
		.client                            = GLSLANG_CLIENT_VULKAN,
		.client_version                    = GLSLANG_TARGET_VULKAN_1_4,
		.target_language                   = GLSLANG_TARGET_SPV,
		.target_language_version           = GLSLANG_TARGET_SPV_1_6,
		.code                              = (c8 *)shader_text.data,
		.default_version                   = 100,
		.default_profile                   = GLSLANG_NO_PROFILE,
		.force_default_version_and_profile = 0,
		.forward_compatible                = 0,
		.messages                          = GLSLANG_MSG_DEFAULT_BIT,
		.resource                          = glslang_default_resource(),
	};
	glslang_shader_t *shader = glslang_shader_create(&input);

	str8 error = {0};
	if (glslang_shader_preprocess(shader, &input)) {
		if (!glslang_shader_parse(shader, &input))
			error = str8("parsing failed");
	} else {
		error = str8("preprocessing failed");
	}

	if (error.len) {
		glslang_log(*arena, name, str8(": "), error, str8("\n"),
		            c_str_to_str8((c8 *)glslang_shader_get_info_log(shader)),
		            c_str_to_str8((c8 *)glslang_shader_get_info_debug_log(shader)));
		glslang_shader_delete(shader);
		shader = 0;
	}

	str8 result = {0};
	if (shader) {
		glslang_program_t *program = glslang_program_create();
		glslang_program_add_shader(program, shader);
		s32 messages = GLSLANG_MSG_DEBUG_INFO_BIT|GLSLANG_MSG_SPV_RULES_BIT|GLSLANG_MSG_VULKAN_RULES_BIT;
		if (glslang_program_link(program, messages)) {
			glslang_spv_options_t options = {
				.validate            = 1,
				.generate_debug_info = 1,
				//.disable_optimizer   = 1,
			};

			glslang_program_add_source_text(program, kind, (c8 *)shader_text.data, shader_text.len);
			glslang_program_SPIRV_generate_with_options(program, kind, &options);

			u32 words   = glslang_program_SPIRV_get_size(program);
			result.data = (u8 *)push_array(arena, u32, words);
			result.len  = words * sizeof(u32);
			glslang_program_SPIRV_get(program, (u32 *)result.data);

			str8 spirv_msg = c_str_to_str8((c8 *)glslang_program_SPIRV_get_messages(program));
			if (spirv_msg.len) glslang_log(*arena, name, str8(": spirv info: "), spirv_msg);
		} else {
			glslang_log(*arena, name, str8(": shader linking failed\n"),
			            c_str_to_str8((c8 *)glslang_program_get_info_log(program)),
			            c_str_to_str8((c8 *)glslang_program_get_info_debug_log(program)));
		}
		glslang_shader_delete(shader);
		glslang_program_delete(program);
	}

	return result;
}

function VkShaderModule
compile_vulkan_shader(VkDevice device, OS *os, Arena arena, u32 kind, str8 shader, str8 name)
{
	VkShaderModule result = 0;

	str8 spirv = glsl_to_spirv(os, &arena, vulkan_shader_kind_to_glslang_shader_kind(kind), shader, name);

	VkShaderModuleCreateInfo create_info = {
		.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = (uz)spirv.len,
		.pCode    = (u32 *)spirv.data,
	};
	if (spirv.len > 0) vkCreateShaderModule(device, &create_info, 0, &result);

	return result;
}

function void
vulkan_pipeline_from_shader_text(VulkanPipeline *vp, VkDevice device, OS *os, Arena arena,
                                 str8 *shader_texts, u32 *shader_kinds, s32 count, str8 name)
{
	VkPipelineShaderStageCreateInfo *infos = push_array(&arena, typeof(*infos), count);

	b32 valid  = 1;
	for (s32 i = 0; i < count; i++) {
		infos[i].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		infos[i].stage  = shader_kinds[i];
		infos[i].module = compile_vulkan_shader(device, os, arena, shader_kinds[i], shader_texts[i], name);
		infos[i].pName  = "main";
		valid &= infos[i].module != 0;
	}

	/* TODO(rnp): only useful for window drawing not for compute only pipeline */
	VkDynamicState dynamic_states[] = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
	};
	VkPipelineDynamicStateCreateInfo dynamic_state_info = {
		.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount = countof(dynamic_states),
		.pDynamicStates    = dynamic_states,
	};

	/* TODO(rnp): this doesn't apply to compute only pipelines */
	VkPipelineVertexInputStateCreateInfo vertex_input_info = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};

	VkPipelineInputAssemblyStateCreateInfo input_assembly_info = {
		.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};

	VkPipelineViewportStateCreateInfo viewport_info = {
		.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1,
		.scissorCount  = 1,
	};

	VkPipelineRasterizationStateCreateInfo rasterization_info = {
		.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL,
		.lineWidth   = 1.0f,
		.cullMode    = VK_CULL_MODE_BACK_BIT,
		.frontFace   = VK_FRONT_FACE_CLOCKWISE,
	};

	/* NOTE(rnp): probably won't use if we aren't doing any 3D rendering */
	VkPipelineMultisampleStateCreateInfo multisampling_info = {
		.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};

	u32 colour_mask = VK_COLOR_COMPONENT_R_BIT|VK_COLOR_COMPONENT_G_BIT|VK_COLOR_COMPONENT_B_BIT|VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendAttachmentState colour_attachment = {
		.colorWriteMask      = colour_mask,
		.blendEnable         = 1,
		.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
		.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		.colorBlendOp        = VK_BLEND_OP_ADD,
		.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
		.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
		.alphaBlendOp        = VK_BLEND_OP_ADD,
	};

	VkPipelineColorBlendStateCreateInfo colour_blend_info = {
		.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.logicOp         = VK_LOGIC_OP_COPY,
		.attachmentCount = 1,
		.pAttachments    = &colour_attachment,
	};

	VkPipelineLayoutCreateInfo pipeline_layout_info = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
	};

	/* TODO(rnp): multiple pipelines */
	vkDestroyPipelineLayout(device, vp->pipeline_layout, 0);
	vkCreatePipelineLayout(device, &pipeline_layout_info, 0, &vp->pipeline_layout);

	VkGraphicsPipelineCreateInfo pipeline_info = {
		.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		.stageCount          = count,
		.pStages             = infos,
		.pVertexInputState   = &vertex_input_info,
		.pInputAssemblyState = &input_assembly_info,
		.pViewportState      = &viewport_info,
		.pRasterizationState = &rasterization_info,
		.pMultisampleState   = &multisampling_info,
		.pDepthStencilState  = 0,
		.pColorBlendState    = &colour_blend_info,
		.pDynamicState       = &dynamic_state_info,
		.layout              = vp->pipeline_layout,
		.renderPass          = vp->render.render_pass,
		.subpass             = 0,
	};

	if (valid) {
		/* TODO(rnp): have a set of default shaders for when compilation fails.
		 * Vulkan has no concept of a 0 shader which does nothing. Visual indication
		 * of brokeness is desirable for debugging */

		/* NOTE(rnp): this could be fancier to avoid it but for now we are okay
		 * with a stall when shaders are reloading */
		switch (vp->kind) {
		case VulkanPipelineKind_Render:{
			vkWaitForFences(device, countof(vp->render.command_buffer_fences),
			                vp->render.command_buffer_fences, 1, U64_MAX);
		}break;
		case VulkanPipelineKind_Compute:{
			vkWaitForFences(device, countof(vp->compute.command_buffer_fences),
			                vp->compute.command_buffer_fences, 1, U64_MAX);
		}break;
		InvalidDefaultCase;
		}

		vkDestroyPipeline(device, vp->pipeline, 0);
		vkCreateGraphicsPipelines(device, 0, 1, &pipeline_info, 0, &vp->pipeline);
		Stream sb = arena_stream(arena);
		stream_append_str8s(&sb, str8("loaded: "), name, str8("\n"));
		os_write_file(os->error_handle, stream_to_str8(&sb));
	}

	for (s32 i = 0; i < count; i++)
		vkDestroyShaderModule(device, infos[i].module, 0);
}

typedef struct ShaderReloadContext ShaderReloadContext;
struct ShaderReloadContext {
	VulkanPipeline        *pipeline;
	VkDevice               device;
	VkShaderStageFlagBits  vulkan_kind;
	// TODO(rnp): probably shader kind

	str8 path;
	str8 name;
	str8 header;

	ShaderReloadContext *next;
};

function str8
shader_text_with_header(ShaderReloadContext *ctx, OS *os, Arena *arena)
{
	Stream sb = arena_stream(*arena);
	stream_append_str8s(&sb, str8("#version 460 core\n\n"), ctx->header);
	// TODO(rnp): custom behaviour per shader kind */

	//stream_append_str8(&sb, str8("\n#line 1\n"));

	str8 result = arena_stream_commit(arena, &sb);
	if (ctx->path.len) {
		str8 file = os_read_whole_file(arena, (c8 *)ctx->path.data);
		assert(file.data == result.data + result.len);
		result.len += file.len;
	}

	/* NOTE(rnp): glslang requires 0 terminated shader string */
	arena_commit(arena, 1);
	result.data[result.len] = 0;

	return result;
}

function FILE_WATCH_CALLBACK_FN(reload_shader)
{
	ShaderReloadContext *src = (typeof(src))user_data;

	s32 shader_count = 1;
	ShaderReloadContext *link = src->next;
	while (link != src) { shader_count++; link = link->next; }

	str8 *shader_texts = push_array(&arena, str8, shader_count);
	u32  *shader_kinds = push_array(&arena, u32,  shader_count);

	s32 index = 0;
	do {
		shader_texts[index] = shader_text_with_header(link, os, &arena);
		shader_kinds[index] = link->vulkan_kind;
		index++;
		link = link->next;
	} while (link != src);

	vulkan_pipeline_from_shader_text(src->pipeline, src->device, os, arena, shader_texts,
	                                 shader_kinds, shader_count, src->name);

	return 1;
}

#if 0
function void
check_for_validation_layers(Arena arena)
{
	u32 layer_count;
	vkEnumerateInstanceLayerProperties(&layer_count, 0);

	VkLayerProperties *layers = push_array(&arena, typeof(*layers), layer_count);
	vkEnumerateInstanceLayerProperties(&layer_count, layers);

	printf("---------------------------------\n");
	printf("supported validation layers: %u\n", layer_count);
	for (u32 i = 0; i < layer_count; i++) {
		printf("%s\n",   layers[i].layerName);
		printf("  %s\n", layers[i].description);
	}
	printf("---------------------------------\n");
}
#endif

struct VulkanSurfaceInfo {
	VkSurfaceCapabilitiesKHR  capabilities;
	VkSurfaceFormatKHR       *formats;
	VkPresentModeKHR         *present_modes;
	u32                       formats_count;
	u32                       present_modes_count;
};

function void
fill_vulkan_surface_info(VkPhysicalDevice device, VkSurfaceKHR surface, struct VulkanSurfaceInfo *si, Arena *arena)
{
	vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device, surface, &si->capabilities);

	vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &si->formats_count, 0);
	if (si->formats_count) {
		si->formats = push_array(arena, typeof(*si->formats), si->formats_count);
		vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &si->formats_count, si->formats);
	}

	vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &si->present_modes_count, 0);
	if (si->present_modes_count) {
		si->present_modes = push_array(arena, typeof(*si->present_modes), si->present_modes_count);
		vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &si->present_modes_count, si->present_modes);
	}
}

/* TODO(rnp): rewrite this to return a list of queues (da). need a presentation queue,
 * transfer queue, compute queue, graphics queue. If only one queue exists we must handle
 * that case */
function b32
device_is_valid(VkPhysicalDevice device, VkSurfaceKHR surface, struct VulkanSurfaceInfo *si, Arena *arena)
{
	b32 result = 0;

	u32 queue_family_count;
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_family_count, 0);

	VkQueueFamilyProperties *queues = push_array(arena, typeof(*queues), queue_family_count);
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_family_count, queues);

	/* TODO(rnp): this potentially needs to be returned */
	s32 presentation_index = -1;

	b32 has_graphics = 0, has_compute = 0, has_transfer = 0;
	for (u32 i = 0; i < queue_family_count; i++) {
		has_graphics |= queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT;
		has_compute  |= queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT;
		has_transfer |= queues[i].queueFlags & VK_QUEUE_TRANSFER_BIT;

		u32 presentation_supported = 0;
		vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentation_supported);

		if (i == 0) assert(presentation_supported); // TODO(rnp): this is just a kludge until multi-queue

		if (presentation_supported)
			presentation_index = (s32)i;
	}
	result = has_graphics && has_compute && has_transfer && (presentation_index != -1);

	////////////////////////////////////////////////
	// NOTE(rnp): required device extension support
	if (result) {
		u32 extension_count;
		vkEnumerateDeviceExtensionProperties(device, 0, &extension_count, 0);
		VkExtensionProperties *device_extensions = push_array(arena, VkExtensionProperties, extension_count);
		vkEnumerateDeviceExtensionProperties(device, 0, &extension_count, device_extensions);

		for (u32 i = 0; i < countof(required_vulkan_extensions); i++) {
			b32 found = 0;
			for (u32 extension = 0; extension < extension_count; extension++) {
				if (c_str_equal(required_vulkan_extensions[i], device_extensions[extension].extensionName)) {
					found = 1;
					break;
				}
			}
			if (!found) { result = 0; break; }
		}

		if (result) {
			fill_vulkan_surface_info(device, surface, si, arena);
			result = si->formats_count != 0 && si->present_modes_count != 0;
		}
	}

	return result;
}

function s32
rate_graphics_device(VkPhysicalDevice device, VkSurfaceKHR surface, Arena arena)
{
	s32 result = -1;

	struct VulkanSurfaceInfo surface_info;
	if (device_is_valid(device, surface, &surface_info, &arena)) {
		VkPhysicalDeviceProperties dp;
		vkGetPhysicalDeviceProperties(device, &dp);

		result = 0;
		if (dp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
			result += 1000;
	}

	return result;
}

function VkPhysicalDevice
find_best_graphics_device(VulkanContext *vctx, Arena arena)
{
	u32 device_count;
	vkEnumeratePhysicalDevices(vctx->handle, &device_count, 0);

	VkPhysicalDevice *devices = push_array(&arena, typeof(*devices), device_count);
	vkEnumeratePhysicalDevices(vctx->handle, &device_count, devices);

	s32 best_score = -1;
	s32 best_index = -1;
	for (u32 i = 0; i < device_count; i++) {
		s32 score = rate_graphics_device(devices[i], vctx->swap_chain.surface, arena);
		if (score > best_score) {
			best_score = score;
			best_index = (s32)i;
		}
	}

	VkPhysicalDevice result = best_index >= 0 ? devices[best_index] : 0;
	if (result) {
		VkPhysicalDeviceProperties dp;
		vkGetPhysicalDeviceProperties(result, &dp);

		vulkan_info("selecting device: %s\n", dp.deviceName);
	} else {
		os_fatal(str8("failed to find a suitable graphics device\n"));
	}

	return result;
}

function VkExtent2D
swap_chain_extent_for_window(GLFWwindow *w, VkSurfaceCapabilitiesKHR *si)
{
	VkExtent2D result = si->currentExtent;
	if (result.width == U32_MAX)
		glfwGetFramebufferSize(w, (s32 *)&result.width, (s32 *)&result.height);

	result.width  = CLAMP(result.width,  si->minImageExtent.width,  si->maxImageExtent.width);
	result.height = CLAMP(result.height, si->minImageExtent.height, si->maxImageExtent.height);

	return result;
}

function void
swap_chain_from_existing(VulkanSwapChain *sc, VkDevice device, VkRenderPass render_pass, VkExtent2D extent,
                         VkSurfaceTransformFlagBitsKHR transform, u32 requested_images, Arena *arena)
{
	VkSwapchainCreateInfoKHR create_info = {
		.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
		.surface          = sc->surface,
		.minImageCount    = requested_images,
		.imageFormat      = sc->surface_format.format,
		.imageColorSpace  = sc->surface_format.colorSpace,
		.imageExtent      = extent,
		.imageArrayLayers = 1,
		.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
		.preTransform     = transform,
		.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
		.clipped          = 1,
		.oldSwapchain     = sc->swap_chain,
		/* NOTE(rnp): guaranteed available and sufficient for this application (normal v-sync) */
		.presentMode      = VK_PRESENT_MODE_FIFO_KHR,
	};

	if (sc->exclusive_queue) {
		create_info.imageSharingMode      = VK_SHARING_MODE_EXCLUSIVE;
		create_info.queueFamilyIndexCount = sc->queue_index;
		create_info.pQueueFamilyIndices   = 0;
	} else {
		InvalidCodePath;
	}

	sc->surface_extent = extent;

	VkSwapchainKHR swap_chain;
	/* TODO(rnp): custom allocator? */
	vkCreateSwapchainKHR(device, &create_info, 0, &swap_chain);

	vkDeviceWaitIdle(device);
	vkDestroySwapchainKHR(device, sc->swap_chain, 0);
	sc->swap_chain = swap_chain;

	u32 image_count;
	vkGetSwapchainImagesKHR(device, sc->swap_chain, &image_count, 0);

	/* NOTE(rnp): just assume this doesn't change at runtime when the swap chain is recreated */
	if (sc->image_count == 0) {
		sc->image_count  = image_count;
		sc->images       = push_array(arena, typeof(*sc->images),       image_count);
		sc->image_views  = push_array(arena, typeof(*sc->image_views),  image_count);
		sc->framebuffers = push_array(arena, typeof(*sc->framebuffers), image_count);
		sc->render_complete_semaphores = push_array(arena, VkSemaphore, image_count);
	} else {
		assert(sc->image_count == image_count);
		for (u32 i = 0; i < sc->image_count; i++) {
			vkDestroyFramebuffer(device, sc->framebuffers[i], 0);
			vkDestroyImageView(device, sc->image_views[i], 0);
			sc->image_views[i]  = 0;
			sc->framebuffers[i] = 0;
		}
	}

	vkGetSwapchainImagesKHR(device, sc->swap_chain, &image_count, sc->images);

	VkImageViewCreateInfo view_info = {
		.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.viewType         = VK_IMAGE_VIEW_TYPE_2D,
		.format           = sc->surface_format.format,
		.components = {
			.r              = VK_COMPONENT_SWIZZLE_IDENTITY,
			.g              = VK_COMPONENT_SWIZZLE_IDENTITY,
			.b              = VK_COMPONENT_SWIZZLE_IDENTITY,
			.a              = VK_COMPONENT_SWIZZLE_IDENTITY,
		},
		.subresourceRange = {
			.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
			.baseMipLevel   = 0,
			.levelCount     = 1,
			.baseArrayLayer = 0,
			.layerCount     = 1,
		},
	};

	VkFramebufferCreateInfo fb_info = {
		.sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		.renderPass      = render_pass,
		.attachmentCount = 1,
		.width           = sc->surface_extent.width,
		.height          = sc->surface_extent.height,
		.layers          = 1,
	};

	for (u32 i = 0; i < sc->image_count; i++) {
		view_info.image = sc->images[i];
		vkCreateImageView(device, &view_info, 0, sc->image_views + i);

		fb_info.pAttachments = sc->image_views + i;
		vkCreateFramebuffer(device, &fb_info, 0, sc->framebuffers + i);
	}
}

function void
init_viewer(ViewerContext *ctx)
{
	ctx->window_size = (sv2){.w = 640, .h = 640};

	if (!glfwInit()) os_fatal(str8("failed to start glfw\n"));

	glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);

	ctx->window = glfwCreateWindow(ctx->window_size.w, ctx->window_size.h, "Camera CNN", 0, 0);
	if (!ctx->window) os_fatal(str8("failed to open window\n"));

	VulkanContext   *v  = &ctx->vulkan;
	VulkanSwapChain *sc = &v->swap_chain;

	VkApplicationInfo app_info = {
		.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName   = "Camera CNN",
		.applicationVersion = VK_MAKE_API_VERSION(0, 1, 0, 0),
		.pEngineName        = "No Engine",
		.engineVersion      = VK_MAKE_API_VERSION(0, 4, 0, 0),
		.apiVersion         = VK_MAKE_API_VERSION(0, 4, 0, 0),
	};

	u32 glfwExtensionCount = 0;
	const char **glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);

	/* TODO(rnp): debug only, and check for these before enabling */
	//check_for_validation_layers(ctx->arena);
	const char *validation_layers[] = {
		"VK_LAYER_KHRONOS_validation",
	};
	VkInstanceCreateInfo instance_create_info = {
		.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo        = &app_info,
		.enabledExtensionCount   = glfwExtensionCount,
		.ppEnabledExtensionNames = glfwExtensions,
		.ppEnabledLayerNames     = validation_layers,
		DEBUG_DECL(.enabledLayerCount = countof(validation_layers))
	};
	vkCreateInstance(&instance_create_info, 0, &v->handle);

	glfwCreateWindowSurface(v->handle, ctx->window, 0, &sc->surface);

	v->physical_device = find_best_graphics_device(v, ctx->arena);

	/* TODO(rnp): for now just use queue 0; later we will need multiple queues for
	 * uploading, compute, and display */
	u32 queue_family_index = 0;
	VkDeviceQueueCreateInfo queue_create_info = {
		.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = queue_family_index,
		.queueCount       = 1,
		.pQueuePriorities = (f32 []){1.0f},
	};

	VkPhysicalDeviceFeatures device_features = {0};
	VkDeviceCreateInfo device_create_info = {
		.sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.pQueueCreateInfos       = &queue_create_info,
		.queueCreateInfoCount    = 1,
		.pEnabledFeatures        = &device_features,
		.ppEnabledExtensionNames = required_vulkan_extensions,
		.enabledExtensionCount   = countof(required_vulkan_extensions),
		/* TODO(rnp): same as instance_create_info */
		.ppEnabledLayerNames     = validation_layers,
		.enabledLayerCount       = countof(validation_layers),
	};
	vkCreateDevice(v->physical_device, &device_create_info, 0, &v->device);

	/* TODO(rnp): same as above, later we need to grab the correct queue */
	vkGetDeviceQueue(v->device, 0, 0, &v->queue);

	VulkanPipeline *rp = &v->render_pipeline;
	rp->kind = VulkanPipelineKind_Render;

	{
		Arena tmp = ctx->arena;
		struct VulkanSurfaceInfo surface_info;
		fill_vulkan_surface_info(v->physical_device, sc->surface, &surface_info, &tmp);
		sc->surface_format = surface_info.formats[0];
		for (u32 i = 0; i < surface_info.formats_count; i++) {
			VkSurfaceFormatKHR f = surface_info.formats[i];
			if (f.format == VK_FORMAT_B8G8R8A8_SRGB && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
				sc->surface_format = f;
				break;
			}
		}

		VkAttachmentDescription colour_attachment = {
			.format         = sc->surface_format.format,
			.samples        = VK_SAMPLE_COUNT_1_BIT,
			.loadOp         = VK_ATTACHMENT_LOAD_OP_CLEAR,
			.storeOp        = VK_ATTACHMENT_STORE_OP_STORE,
			.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
			.initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED,
			.finalLayout    = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		};

		VkAttachmentReference colour_attachment_reference = {
			.attachment = 0,
			.layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		};

		VkSubpassDescription subpass = {
			.pipelineBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS,
			.colorAttachmentCount = 1,
			.pColorAttachments    = &colour_attachment_reference,
		};

		VkSubpassDependency dependency = {
			.srcSubpass    = VK_SUBPASS_EXTERNAL,
			.dstSubpass    = 0,
			.srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			.srcAccessMask = 0,
			.dstStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		};

		VkRenderPassCreateInfo render_pass_info = {
			.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
			.attachmentCount = 1,
			.pAttachments    = &colour_attachment,
			.subpassCount    = 1,
			.pSubpasses      = &subpass,
			.dependencyCount = 1,
			.pDependencies   = &dependency,
		};

		vkCreateRenderPass(v->device, &render_pass_info, 0, &rp->render.render_pass);

		VkExtent2D extent = swap_chain_extent_for_window(ctx->window, &surface_info.capabilities);

		sc->queue_index     = 0;
		sc->exclusive_queue = 1;

		/* TODO(rnp): this could probably be higher */
		u32 image_count = surface_info.capabilities.minImageCount + 1;
		if (surface_info.capabilities.maxImageCount > 0 &&
		    image_count > surface_info.capabilities.maxImageCount)
		{
			image_count = surface_info.capabilities.maxImageCount;
		}

		swap_chain_from_existing(&v->swap_chain, v->device, rp->render.render_pass, extent,
		                         surface_info.capabilities.currentTransform, image_count, &ctx->arena);
	}

	VkCommandPoolCreateInfo command_pool_info = {
		.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = queue_family_index,
	};

	vkCreateCommandPool(v->device, &command_pool_info, 0, &v->command_pool);

	VkCommandBufferAllocateInfo command_buffer_info = {
		.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool        = v->command_pool,
		.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = countof(rp->render.command_buffers),
	};
	vkAllocateCommandBuffers(v->device, &command_buffer_info, rp->render.command_buffers);

	VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	VkFenceCreateInfo fence_info = {
		.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
		.flags = VK_FENCE_CREATE_SIGNALED_BIT,
	};

	for (u32 i = 0; i < sc->image_count; i++)
		vkCreateSemaphore(v->device, &semaphore_info, 0, sc->render_complete_semaphores + i);

	for EachElement(rp->render.command_buffer_fences, it) {
		vkCreateSemaphore(v->device, &semaphore_info, 0, sc->image_available_semaphores + it);
		vkCreateFence(v->device, &fence_info, 0, rp->render.command_buffer_fences + it);
	}

	ShaderReloadContext *render = push_struct(&ctx->arena, typeof(*render));
	render->pipeline    = rp;
	render->device      = v->device;
	render->path        = str8("render.frag.glsl");
	render->name        = str8("render (frag)");
	render->vulkan_kind = VK_SHADER_STAGE_FRAGMENT_BIT;
	render->header      = str8(""
	"layout(location = 0) in  vec3 colour;\n"
	"layout(location = 0) out vec4 out_colour;\n\n"
	"");

	render->next = push_struct(&ctx->arena, typeof(*render));
	render->next->vulkan_kind = VK_SHADER_STAGE_VERTEX_BIT;
	render->next->next        = render;
	render->next->name        = str8("render (vert)");
	render->next->header      = str8(""
	"layout(location = 0) out vec3 f_colour;\n\n"
	"vec2 positions[3] = {\n"
	"\tvec2(0.0, -0.5),\n"
	"\tvec2(0.5, 0.5),\n"
	"\tvec2(-0.5, 0.5)\n"
	"};\n"
	"vec3 colours[3] = {\n"
	"\tvec3(1.0, 0.0, 0.0),\n"
	"\tvec3(0.0, 1.0, 0.0),\n"
	"\tvec3(0.0, 0.0, 1.0)\n"
	"};\n"
	"\n"
	"void main()\n"
	"{\n"
	"\tf_colour    = colours[gl_VertexIndex];\n"
	"\tgl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);\n"
	"}\n"
	"");
	reload_shader(&ctx->os, render->path, (sptr)render, ctx->arena);
	os_add_file_watch(&ctx->os, &ctx->arena, render->path, reload_shader, (sptr)render);

	glfwSetWindowUserPointer(ctx->window, ctx);
	glfwSetKeyCallback(ctx->window, key_callback);
	glfwSetFramebufferSizeCallback(ctx->window, fb_callback);

	#if 0
	glfwSetScrollCallback(ctx->window, scroll_callback);
	#endif
}

function void
begin_frame(VulkanContext *v)
{
	VulkanSwapChain *sc = &v->swap_chain;
	VulkanPipeline  *rp = &v->render_pipeline;

	u32 index = sc->current_frame_index;
	vkWaitForFences(v->device, 1, rp->render.command_buffer_fences + index, 0, U64_MAX);
	vkResetFences(v->device, 1, rp->render.command_buffer_fences + index);
	vkAcquireNextImageKHR(v->device, sc->swap_chain, U64_MAX,
	                      sc->image_available_semaphores[index], 0,
	                      &sc->framebuffer_index);

	/* TODO(rnp): random_uniform to scale speed */
	local_persist f32 h_cycle_t;
	h_cycle_t += CYCLE_T_UPDATE_SPEED * dt_for_frame;
	if (h_cycle_t > 1.0f) h_cycle_t -= 1.0f;
	v4 clear_colour = hsv_to_rgb((v4){{h_cycle_t, 0.7f, 0.5f, 1.0f}});

	VkCommandBufferBeginInfo begin_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

	VkRenderPassBeginInfo render_pass_info = {
		.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		.renderPass      = rp->render.render_pass,
		.framebuffer     = sc->framebuffers[sc->framebuffer_index],
		.renderArea = {
			.extent        = sc->surface_extent,
		},
		.clearValueCount = 1,
		.pClearValues    = (VkClearValue *)clear_colour.E,
	};

	VkRect2D   scissor  = {.extent = sc->surface_extent};
	VkViewport viewport = {
		.x        = 0.0f,
		.y        = 0.0f,
		.width    = (f32)sc->surface_extent.width,
		.height   = (f32)sc->surface_extent.height,
		.minDepth = 0.0f,
		.maxDepth = 1.0f,
	};

	vkResetCommandBuffer(rp->render.command_buffers[index], 0);
	vkBeginCommandBuffer(rp->render.command_buffers[index], &begin_info);
	vkCmdBeginRenderPass(rp->render.command_buffers[index], &render_pass_info, VK_SUBPASS_CONTENTS_INLINE);
	vkCmdBindPipeline(rp->render.command_buffers[index], VK_PIPELINE_BIND_POINT_GRAPHICS, rp->pipeline);
	vkCmdSetViewport(rp->render.command_buffers[index], 0, 1, &viewport);
	vkCmdSetScissor(rp->render.command_buffers[index], 0, 1, &scissor);
}

function void
end_frame(VulkanContext *v, GLFWwindow *window, Arena arena)
{
	VulkanSwapChain *sc = &v->swap_chain;
	VulkanPipeline  *rp = &v->render_pipeline;

	u32 index = sc->current_frame_index;
	VkPipelineStageFlags wait_stages[] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
	VkSubmitInfo submit_info = {
		.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.signalSemaphoreCount = 1,
		.pSignalSemaphores    = sc->render_complete_semaphores + sc->framebuffer_index,
		.waitSemaphoreCount   = 1,
		.pWaitSemaphores      = sc->image_available_semaphores + index,
		.pWaitDstStageMask    = wait_stages,
		.commandBufferCount   = 1,
		.pCommandBuffers      = rp->render.command_buffers + index,
	};

	VkPresentInfoKHR present_info = {
		.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
		.waitSemaphoreCount = 1,
		.pWaitSemaphores    = sc->render_complete_semaphores + sc->framebuffer_index,
		.swapchainCount     = 1,
		.pSwapchains        = &sc->swap_chain,
		.pImageIndices      = &sc->framebuffer_index,
	};

	vkCmdEndRenderPass(rp->render.command_buffers[index]);
	vkEndCommandBuffer(rp->render.command_buffers[index]);
	vkQueueSubmit(v->queue, 1, &submit_info, rp->render.command_buffer_fences[index]);
	VkResult pres = vkQueuePresentKHR(v->queue, &present_info);
	if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR || sc->framebuffer_resize) {
		sc->framebuffer_resize = 0;
		struct VulkanSurfaceInfo surface_info;
		fill_vulkan_surface_info(v->physical_device, sc->surface, &surface_info, &arena);
		/* TODO(rnp): handle surface format change */

		VkExtent2D extent = swap_chain_extent_for_window(window, &surface_info.capabilities);
		swap_chain_from_existing(&v->swap_chain, v->device, rp->render.render_pass, extent,
		                         surface_info.capabilities.currentTransform, sc->image_count, &arena);
	}

	sc->current_frame_index = (sc->current_frame_index + 1) % MAX_RENDER_FRAMES_IN_FLIGHT;
}

function void
viewer_frame_step(ViewerContext *ctx, f32 dt)
{
	ctx->should_exit |= (b32)glfwWindowShouldClose(ctx->window);
	dt_for_frame = dt;

	VulkanPipeline *rp = &ctx->vulkan.render_pipeline;
	begin_frame(&ctx->vulkan);
	vkCmdDraw(rp->render.command_buffers[ctx->vulkan.swap_chain.current_frame_index], 3, 1, 0, 0);
	end_frame(&ctx->vulkan, ctx->window, ctx->arena);
}
