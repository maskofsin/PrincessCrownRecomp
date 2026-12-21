#ifdef _WIN32
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <SDL2/SDL_syswm.h>
#endif

#include "vulkan_renderer.h"
#include "saturn.h"
#include "geometry_interp.h"
#include "game_overlay_vk.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#ifdef _WIN32
#include <vulkan/vulkan_win32.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
/* Local COM IIDs + dynamic entry points avoid adding -ld3d11/-ldxgi/-luuid
 * link dependencies to build/test scripts while keeping D3D11 untouched on
 * discrete GPUs or non-Windows hosts. */
static const GUID kIID_IDXGIFactory5 = {
    0x7632e1f5u, 0xee65u, 0x4dcau,
    { 0x87u, 0xfdu, 0x84u, 0xcdu, 0x75u, 0xf8u, 0x83u, 0x8du }
};
static const GUID kIID_IDXGIResource1 = {
    0x30961379u, 0x4609u, 0x4a41u,
    { 0x99u, 0x8eu, 0x54u, 0xfeu, 0x56u, 0x7eu, 0xe0u, 0xc1u }
};
static const GUID kIID_ID3D11Texture2D = {
    0x6f15aaf2u, 0xd208u, 0x4e89u,
    { 0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu }
};
typedef HRESULT (WINAPI *pfn_CreateDXGIFactory1)(REFIID riid, void **ppFactory);
typedef HRESULT (WINAPI *pfn_D3D11CreateDevice)(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
    UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    UINT SDKVersion, ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext);
#define DXGI_SHARED_SLOTS 2u
#endif

#define VK_CHECK(call) do { VkResult _r = (call); if (_r != VK_SUCCESS) { \
    set_error(error, error_size, "%s failed (%d)", #call, (int)_r); goto fail; \
} } while (0)

#define MAX_VDP1_OPS 262144u
#define PARAM_WORDS  784u
#define FB_PIXELS    (512u * 256u)
#define VDP1_TILE_W  16u
#define VDP1_TILES_X 32u
#define VDP1_TILES_Y 16u
#define VDP1_TILES   (VDP1_TILES_X * VDP1_TILES_Y)
#define MAX_TILE_REFS 4194304u

static void set_error(char *out, size_t size, const char *fmt, ...);

static int vcell_slot_has(const saturn *s, unsigned slot, unsigned value)
{
    unsigned bank;
    for (bank = 0; bank < 4; bank++) {
        unsigned off = 0x10u + bank * 4u + (slot >= 4u ? 2u : 0u);
        unsigned sh = (3u - (slot & 3u)) * 4u;
        if (((unsigned)s->vdp2_reg[off >> 1] >> sh & 0xFu) == value) return 1;
    }
    return 0;
}

/* Pack Ymir's VRAM-cycle-derived vertical-cell-scroll fetch parameters for
 * the VDP2 shader.  Doing this once per frame avoids scanning 32 cycle slots
 * for every output pixel. */
static void vcell_gpu_params(const saturn *s, uint32_t *rp)
{
    unsigned scr = s->vdp2_reg[0x9A >> 1];
    int enabled[2] = { (scr & 0x0001u) != 0, (scr & 0x0100u) != 0 };
    uint32_t cursor = 0, meta[2] = {0, 0};
    unsigned slot;

    rp[262] = ((uint32_t)(s->vdp2_reg[0x9C >> 1] & 7u) << 17)
            | ((uint32_t)((s->vdp2_reg[0x9E >> 1] >> 1) & 0x7FFFu) << 2);
    for (slot = 0; slot < 8; slot++) {
        if (enabled[0] && vcell_slot_has(s, slot, 0xCu)) {
            meta[0] = cursor | ((slot >= 3u) << 20) | ((slot >= 2u) << 21);
            cursor += 4;
        }
        if (enabled[1] && vcell_slot_has(s, slot, 0xDu)) {
            meta[1] = cursor | ((slot >= 3u) << 20);
            cursor += 4;
        }
    }
    rp[263] = cursor;
    rp[264] = meta[0];
    rp[265] = meta[1];
}

typedef struct vkbuf {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *map;
    VkDeviceSize size;
} vkbuf;

struct saturn_vk_renderer {
    SDL_Window *window;
    saturn *system;
    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    VkPhysicalDeviceType device_type;
    uint32_t device_vendor_id;
    char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
#ifdef _WIN32
    int use_dxgi;
    uint8_t device_luid[8];
    int device_luid_valid;
    HWND dxgi_hwnd;
    HMODULE dxgi_dll;
    HMODULE d3d11_dll;
    IDXGIFactory5 *dxgi_factory;
    ID3D11Device *d3d_device;
    ID3D11DeviceContext *d3d_ctx;
    IDXGISwapChain1 *dxgi_swapchain;
    int dxgi_allow_tearing;
    ID3D11Texture2D *dxgi_tex[DXGI_SHARED_SLOTS];
    HANDLE dxgi_handles[DXGI_SHARED_SLOTS];
    VkDeviceMemory dxgi_vk_mem[DXGI_SHARED_SLOTS];
    ID3D11Query *dxgi_query[DXGI_SHARED_SLOTS];
    int dxgi_query_pending[DXGI_SHARED_SLOTS];
    uint32_t dxgi_next_idx;
    PFN_vkGetMemoryWin32HandlePropertiesKHR vk_get_win32_mem_props;
#endif

    VkSwapchainKHR swapchain;
    VkFormat swap_format;
    VkExtent2D swap_extent;
    VkImage *swap_images;
    VkSemaphore *present_ready; /* Indexed by acquired image, not frame. */
    uint32_t swap_count;

    VkCommandPool command_pool;
    VkCommandBuffer command;
    VkSemaphore acquired;
    VkFence fence;

    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet desc_set;
    VkPipelineLayout pipeline_layout;
    VkPipeline vdp1_pipeline, vdp2_pipeline;

    vkbuf v1ram, v2ram, cram, params, ops, fb, mesh, tile_headers, tile_refs;
    VkImage output;
    VkDeviceMemory output_memory;
    VkImageView output_view;
    int output_ready;

    saturn_vk_vdp1_op *pending;
    uint32_t pending_count, pending_cap;
    int queue_overflow_reported;
    uint32_t present_index;
    int present_pending;
    saturn_vk_vdp1_op *geometry[2];
    unsigned geometry_count[2];
    uint64_t command_revision,geometry_revision[2],history_revision;
    int interpolate, core_only, replaying, history_valid;
    unsigned history_count, blend_count, matched, picture_count;
    uint64_t geometry_stamp;unsigned geometry_span,geometry_age;
    saturn_vk_vdp1_op picture_ops[8192];
    int history_width, history_height;
    saturn_vk_vdp1_op *history, *blend;
    uint8_t *history_vram;
    uint8_t *geometry_vram[2],*picture_vram;
    uint8_t geometry_material_valid[2];
    int picture_vram_pending;
    uint8_t *rotation_history,*rotation_previous,*cram_history,*cram_previous;
    uint16_t rotation_regs[256],previous_regs[256];
    int rotation_valid,rotation_pair,rotation_upload_pending;
    float picture_alpha;
    vkbuf saved_fb, saved_mesh;
    saturn_runtime_settings quality;
    unsigned quality_capacity;
    vkbuf quality_fb,quality_mesh;
    VkImage quality_output,quality_resolved;
    VkImageView quality_view,resolved_view;
    VkDeviceMemory quality_memory,resolved_memory;
    VkDescriptorSet quality_desc,quality_hold_desc,post_desc;
    VkDescriptorSetLayout post_desc_layout;
    VkDescriptorPool post_desc_pool;
    VkPipelineLayout post_layout;
    VkPipeline post_pipeline;
    int quality_ready,resolved_ready;
    VkImage present_output;
    VkImageView present_view;
    VkDeviceMemory present_memory;
    VkDescriptorSet present_desc;
    int present_width,present_height,present_output_ready;
    VkImageView present_bound_src;
    VkImage presented_output;
    int presented_width,presented_height;
    game_overlay_vk *overlay;
    const game_overlay_draw_data *overlay_draw;
};

static int quality_active(const saturn_vk_renderer *r) {
    return r->quality.internal_scale>1||r->quality.texture_filter||
           r->quality.antialiasing||r->quality.model_smoothing;
}
static int display_post_active(const saturn_vk_renderer *r) {
    return r->quality.present_filter==1||r->quality.pixel_upscaler>0||
           r->quality.crt_mode>0||r->quality.color_mode>0;
}
static void compute_present_rect(int outw,int outh,int natw,int nath,int aspect_mode,
                                 int *x0,int *y0,int *x1,int *y1) {
    if(aspect_mode==2) { *x0=0;*y0=0;*x1=outw;*y1=outh; return; }
    if(aspect_mode==1 && natw>0 && nath>0 && outw>=natw && outh>=nath) {
        int kx=outw/natw,ky=outh/nath,k=kx<ky?kx:ky;
        if(k<1)k=1;
        int w=natw*k,h=nath*k;
        *x0=(outw-w)/2;*y0=(outh-h)/2;*x1=*x0+w;*y1=*y0+h;
        return;
    }
    *x0=0;*y0=0;*x1=outw;*y1=outh;
    if(outw*3<=outh*4){int h=outw*3/4;*y0=(outh-h)/2;*y1=*y0+h;}
    else{int w=outh*4/3;*x0=(outw-w)/2;*x1=*x0+w;}
}
static unsigned quality_scale(const saturn_vk_renderer *r) {
    unsigned scale=r->quality.internal_scale>0?(unsigned)r->quality.internal_scale:1u;
    return scale*(r->quality.model_smoothing?2u:1u);
}

static int op_bounds(const saturn_vk_vdp1_op *o, int *x0, int *y0, int *x1, int *y1)
{
    if (o->kind == SATURN_VK_VDP1_ERASE) {
        *x0=o->xy[0];*y0=o->xy[1];*x1=o->xy[2]-1;*y1=o->xy[3];
    } else if (o->kind == SATURN_VK_VDP1_FB_WRITE) {
        uint32_t first=(o->chr&(VDP1_FB_SZ-1u))>>1;
        uint32_t last=((o->chr&(VDP1_FB_SZ-1u))+o->tw-1u)>>1;
        *x0=(int)(first%512u);*y0=(int)(first/512u);
        *x1=(int)(last%512u);*y1=(int)(last/512u);
    } else if (o->kind == SATURN_VK_VDP1_LINE) {
        *x0=o->xy[0]<o->xy[2]?o->xy[0]:o->xy[2];*x1=o->xy[0]>o->xy[2]?o->xy[0]:o->xy[2];
        *y0=o->xy[1]<o->xy[3]?o->xy[1]:o->xy[3];*y1=o->xy[1]>o->xy[3]?o->xy[1]:o->xy[3];
        --*x0;--*y0;++*x1;++*y1;
    } else {
        *x0=*x1=(int)floorf(geometry_xy(o,0));*y0=*y1=(int)floorf(geometry_xy(o,1));
        for(int k=1;k<4;k++){int x=(int)floorf(geometry_xy(o,k*2)),y=(int)floorf(geometry_xy(o,k*2+1));if(x<*x0)*x0=x;if(x>*x1)*x1=x;if(y<*y0)*y0=y;if(y>*y1)*y1=y;}
    }
    if(o->flip & SATURN_GEOMETRY_FLOAT){--*x0;--*y0;++*x1;++*y1;}
    if(o->kind==SATURN_VK_VDP1_QUAD||o->kind==SATURN_VK_VDP1_LINE){if(*x1>o->sys_x1)*x1=o->sys_x1;if(*y1>o->sys_y1)*y1=o->sys_y1;}
    if(o->flip&0x78000000u){(*x0)--;(*y0)--;(*x1)++;(*y1)++;}
    /* Tile coverage is in framebuffer rows, while clipping and the queued
     * vertices remain in draw coordinates. Erases and bus writes bypass DIE. */
    if((o->kind==SATURN_VK_VDP1_QUAD||o->kind==SATURN_VK_VDP1_LINE) &&
       (o->flip&SATURN_VDP1_DIE)) { *y0 >>= 1; *y1 >>= 1; }
    if(*x0<0)*x0=0;if(*y0<0)*y0=0;if(*x1>511)*x1=511;if(*y1>255)*y1=255;
    return *x0<=*x1&&*y0<=*y1;
}

static int build_tiles(saturn_vk_renderer *r,const saturn_vk_vdp1_op *draw_ops,unsigned draw_count,char *error,size_t error_size)
{
    uint32_t counts[VDP1_TILES]={0},cursor[VDP1_TILES];
    uint64_t total=0;
    for(uint32_t i=0;i<draw_count;i++){
        int x0,y0,x1,y1;if(!op_bounds(&draw_ops[i],&x0,&y0,&x1,&y1))continue;
        for(uint32_t ty=(uint32_t)y0/VDP1_TILE_W;ty<=(uint32_t)y1/VDP1_TILE_W;ty++)
            for(uint32_t tx=(uint32_t)x0/VDP1_TILE_W;tx<=(uint32_t)x1/VDP1_TILE_W;tx++)counts[ty*VDP1_TILES_X+tx]++;
    }
    uint32_t *head=r->tile_headers.map;
    for(uint32_t t=0;t<VDP1_TILES;t++){head[t*2]=(uint32_t)total;head[t*2+1]=counts[t];cursor[t]=(uint32_t)total;total+=counts[t];}
    if(total>MAX_TILE_REFS){set_error(error,error_size,"VDP1 tile reference overflow: %llu",(unsigned long long)total);return 0;}
    uint32_t *ref=r->tile_refs.map;
    for(uint32_t i=0;i<draw_count;i++){
        int x0,y0,x1,y1;if(!op_bounds(&draw_ops[i],&x0,&y0,&x1,&y1))continue;
        for(uint32_t ty=(uint32_t)y0/VDP1_TILE_W;ty<=(uint32_t)y1/VDP1_TILE_W;ty++)
            for(uint32_t tx=(uint32_t)x0/VDP1_TILE_W;tx<=(uint32_t)x1/VDP1_TILE_W;tx++){uint32_t t=ty*VDP1_TILES_X+tx;ref[cursor[t]++]=i;}
    }
    return 1;
}

static void upload_cpu_framebuffers(saturn_vk_renderer *r, const saturn *s)
{
    uint32_t *gf=r->fb.map,*gm=r->mesh.map;
    for(uint32_t b=0;b<2;b++)for(uint32_t i=0;i<FB_PIXELS;i++){
        uint32_t o=i*2u;
        gf[b*FB_PIXELS+i]=((uint32_t)s->vdp1_fb[b][o]<<8)|s->vdp1_fb[b][o+1];
        gm[b*FB_PIXELS+i]=((uint32_t)s->vdp1_meshfb[b][o]<<8)|s->vdp1_meshfb[b][o+1];
    }
}

static void set_error(char *out, size_t size, const char *fmt, ...)
{
    va_list ap;
    if (!out || !size) return;
    va_start(ap, fmt);
    vsnprintf(out, size, fmt, ap);
    va_end(ap);
}

static uint32_t find_memory(saturn_vk_renderer *r, uint32_t bits,
                            VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(r->physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & wanted) == wanted)
            return i;
    return UINT32_MAX;
}

static int make_buffer(saturn_vk_renderer *r, vkbuf *b, VkDeviceSize size,
                       char *error, size_t error_size)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    uint32_t mt;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(r->device, &bi, NULL, &b->buffer));
    vkGetBufferMemoryRequirements(r->device, b->buffer, &mr);
    mt = find_memory(r, mr.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        set_error(error, error_size, "Vulkan device has no coherent host-visible storage memory");
        goto fail;
    }
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    VK_CHECK(vkAllocateMemory(r->device, &ai, NULL, &b->memory));
    VK_CHECK(vkBindBufferMemory(r->device, b->buffer, b->memory, 0));
    VK_CHECK(vkMapMemory(r->device, b->memory, 0, size, 0, &b->map));
    b->size = size;
    memset(b->map, 0, (size_t)size);
    return 1;
fail:
    return 0;
}

static void free_buffer(saturn_vk_renderer *r, vkbuf *b)
{
    if (!r->device) return;
    if (b->map) vkUnmapMemory(r->device, b->memory);
    if (b->buffer) vkDestroyBuffer(r->device, b->buffer, NULL);
    if (b->memory) vkFreeMemory(r->device, b->memory, NULL);
    memset(b, 0, sizeof *b);
}

static int has_device_extension(VkPhysicalDevice p, const char *name)
{
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(p, NULL, &n, NULL);
    VkExtensionProperties *e = n ? malloc((size_t)n * sizeof *e) : NULL;
    if (n && !e) return 0;
    vkEnumerateDeviceExtensionProperties(p, NULL, &n, e);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) found = 1;
    free(e);
    return found;
}

static int resolve_gpu_preference(int gpu_preference)
{
    const char *env = getenv("SATURN_VK_GPU");
    if (env && *env) {
        if (!strcmp(env, "igpu") || !strcmp(env, "integrated") || !strcmp(env, "eco") || !strcmp(env, "1"))
            return 1;
        if (!strcmp(env, "dgpu") || !strcmp(env, "discrete") || !strcmp(env, "2"))
            return 2;
        if (!strcmp(env, "auto") || !strcmp(env, "0"))
            return 0;
    }
    return gpu_preference;
}

static int choose_device(saturn_vk_renderer *r, int gpu_preference, char *error, size_t error_size)
{
    uint32_t n = 0;
    int pref = resolve_gpu_preference(gpu_preference);
    VK_CHECK(vkEnumeratePhysicalDevices(r->instance, &n, NULL));
    if (!n) { set_error(error, error_size, "No Vulkan physical device found"); goto fail; }
    VkPhysicalDevice *list = malloc((size_t)n * sizeof *list);
    if (!list) { set_error(error, error_size, "out of memory"); goto fail; }
    VK_CHECK(vkEnumeratePhysicalDevices(r->instance, &n, list));
    int best_score = -1;
    for (uint32_t d = 0; d < n; d++) {
        uint32_t qn = 0;
        VkPhysicalDeviceIDProperties idp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
        VkPhysicalDeviceProperties2 pp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        pp2.pNext = &idp;
        vkGetPhysicalDeviceProperties2(list[d], &pp2);
        const VkPhysicalDeviceProperties *pp = &pp2.properties;
        if (!has_device_extension(list[d], VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(list[d], &qn, NULL);
        VkQueueFamilyProperties *qp = malloc((size_t)qn * sizeof *qp);
        if (!qp) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(list[d], &qn, qp);
        for (uint32_t q = 0; q < qn; q++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(list[d], q, r->surface, &present);
            if (!present || !(qp[q].queueFlags & VK_QUEUE_COMPUTE_BIT) ||
                !(qp[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            int score;
            if (pref == 1) {
                score = pp->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 300
                      : pp->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 200 : 100;
            } else {
                score = pp->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 300
                      : pp->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 200 : 100;
            }
            if (score > best_score) {
                best_score = score; r->physical = list[d]; r->queue_family = q;
                r->device_type = pp->deviceType;
                r->device_vendor_id = pp->vendorID;
                strncpy(r->device_name, pp->deviceName, sizeof r->device_name - 1);
                r->device_name[sizeof r->device_name - 1] = '\0';
#ifdef _WIN32
                r->device_luid_valid = idp.deviceLUIDValid != VK_FALSE;
                if (r->device_luid_valid) memcpy(r->device_luid, idp.deviceLUID, 8);
#endif
            }
        }
        free(qp);
    }
    free(list);
    if (!r->physical) { set_error(error, error_size, "No Vulkan graphics/compute/present queue found"); goto fail; }
    return 1;
fail:
    return 0;
}

#ifdef _WIN32
static void dxgi_destroy_targets(saturn_vk_renderer *r)
{
    if (r->overlay) game_overlay_vk_clear_targets(r->overlay);
    for (uint32_t i = 0; i < DXGI_SHARED_SLOTS; i++) {
        if (r->device && r->swap_images && i < r->swap_count && r->swap_images[i])
            vkDestroyImage(r->device, r->swap_images[i], NULL);
        if (r->device && r->dxgi_vk_mem[i])
            vkFreeMemory(r->device, r->dxgi_vk_mem[i], NULL);
        r->dxgi_vk_mem[i] = VK_NULL_HANDLE;
        if (r->dxgi_handles[i]) {
            CloseHandle(r->dxgi_handles[i]);
            r->dxgi_handles[i] = NULL;
        }
        if (r->dxgi_tex[i]) {
            ID3D11Texture2D_Release(r->dxgi_tex[i]);
            r->dxgi_tex[i] = NULL;
        }
        if (r->dxgi_query[i]) {
            ID3D11Query_Release(r->dxgi_query[i]);
            r->dxgi_query[i] = NULL;
        }
        r->dxgi_query_pending[i] = 0;
    }
    free(r->swap_images);
    r->swap_images = NULL;
    r->swap_count = 0;
    r->dxgi_next_idx = 0;
}

static void dxgi_shutdown(saturn_vk_renderer *r)
{
    dxgi_destroy_targets(r);
    if (r->d3d_ctx) {
        ID3D11DeviceContext_ClearState(r->d3d_ctx);
        ID3D11DeviceContext_Flush(r->d3d_ctx);
    }
    if (r->dxgi_swapchain) { IDXGISwapChain1_Release(r->dxgi_swapchain); r->dxgi_swapchain = NULL; }
    if (r->d3d_ctx)        { ID3D11DeviceContext_Release(r->d3d_ctx);    r->d3d_ctx = NULL; }
    if (r->d3d_device)     { ID3D11Device_Release(r->d3d_device);        r->d3d_device = NULL; }
    if (r->dxgi_factory)   { IDXGIFactory5_Release(r->dxgi_factory);     r->dxgi_factory = NULL; }
    if (r->d3d11_dll)      { FreeLibrary(r->d3d11_dll);                  r->d3d11_dll = NULL; }
    if (r->dxgi_dll)       { FreeLibrary(r->dxgi_dll);                   r->dxgi_dll = NULL; }
    r->dxgi_hwnd = NULL;
    r->use_dxgi = 0;
}

static int dxgi_get_client_extent(saturn_vk_renderer *r, VkExtent2D *out)
{
    RECT rc;
    if (r->dxgi_hwnd && GetClientRect(r->dxgi_hwnd, &rc)) {
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) return 0;
        out->width = (uint32_t)w;
        out->height = (uint32_t)h;
        return 1;
    }
    int dw = 0, dh = 0;
    SDL_Vulkan_GetDrawableSize(r->window, &dw, &dh);
    if (dw <= 0 || dh <= 0) return 0;
    out->width = (uint32_t)dw;
    out->height = (uint32_t)dh;
    return 1;
}

static int dxgi_init_device(saturn_vk_renderer *r)
{
    SDL_SysWMinfo wmi;
    SDL_VERSION(&wmi.version);
    if (!SDL_GetWindowWMInfo(r->window, &wmi) || wmi.subsystem != SDL_SYSWM_WINDOWS || !wmi.info.win.window)
        return 0;
    r->dxgi_hwnd = wmi.info.win.window;
    r->dxgi_dll = LoadLibraryA("dxgi.dll");
    r->d3d11_dll = LoadLibraryA("d3d11.dll");
    if (!r->dxgi_dll || !r->d3d11_dll) { dxgi_shutdown(r); return 0; }
    pfn_CreateDXGIFactory1 pCreateFactory =
        (pfn_CreateDXGIFactory1)(void *)GetProcAddress(r->dxgi_dll, "CreateDXGIFactory1");
    pfn_D3D11CreateDevice pCreateDevice =
        (pfn_D3D11CreateDevice)(void *)GetProcAddress(r->d3d11_dll, "D3D11CreateDevice");
    if (!pCreateFactory || !pCreateDevice) { dxgi_shutdown(r); return 0; }

    if (FAILED(pCreateFactory(&kIID_IDXGIFactory5, (void **)&r->dxgi_factory)) || !r->dxgi_factory) {
        dxgi_shutdown(r);
        return 0;
    }
    IDXGIAdapter1 *adapter = NULL;
    for (UINT i = 0; ; i++) {
        IDXGIAdapter1 *cand = NULL;
        if (FAILED(IDXGIFactory5_EnumAdapters1(r->dxgi_factory, i, &cand)) || !cand) break;
        DXGI_ADAPTER_DESC1 desc;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(cand, &desc))) {
            int match = r->device_luid_valid
                ? (memcmp(&desc.AdapterLuid, r->device_luid, 8) == 0)
                : (desc.VendorId == r->device_vendor_id);
            if (match && !adapter) { adapter = cand; continue; }
        }
        IDXGIAdapter1_Release(cand);
    }
    if (!adapter) { dxgi_shutdown(r); return 0; }

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = pCreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN,
        NULL, 0, NULL, 0, D3D11_SDK_VERSION, &r->d3d_device, &fl, &r->d3d_ctx);
    IDXGIAdapter1_Release(adapter);
    if (FAILED(hr) || !r->d3d_device || !r->d3d_ctx) { dxgi_shutdown(r); return 0; }

    /* DXGI_SWAP_EFFECT_FLIP_DISCARD with Present(0, 0) (no ALLOW_TEARING) is
     * Windows's tear-free triple-buffered mailbox/fast-sync mode: DWM latches
     * complete frames on VBlank (zero tearing) without blocking or quantizing
     * 59.83 Hz gameplay to 50/30 FPS. Only opt into tearing if requested. */
    r->dxgi_allow_tearing = 0;
    if (getenv("SATURN_DXGI_TEARING") && strcmp(getenv("SATURN_DXGI_TEARING"), "0") != 0) {
        BOOL tearing = FALSE;
        if (SUCCEEDED(IDXGIFactory5_CheckFeatureSupport(r->dxgi_factory,
                DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing))) {
            r->dxgi_allow_tearing = tearing ? 1 : 0;
        }
    }
    return 1;
}

static int dxgi_create_targets(saturn_vk_renderer *r, VkExtent2D extent,
                               char *error, size_t error_size)
{
    if (!r->vk_get_win32_mem_props) {
        set_error(error, error_size, "vkGetMemoryWin32HandlePropertiesKHR unavailable");
        goto fail;
    }
    r->swap_images = calloc(DXGI_SHARED_SLOTS, sizeof *r->swap_images);
    if (!r->swap_images) { set_error(error, error_size, "out of memory"); goto fail; }
    r->swap_count = DXGI_SHARED_SLOTS;
    r->swap_format = VK_FORMAT_B8G8R8A8_UNORM;
    r->swap_extent = extent;

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = extent.width;
    td.Height = extent.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    D3D11_QUERY_DESC qd;
    memset(&qd, 0, sizeof qd);
    qd.Query = D3D11_QUERY_EVENT;

    for (uint32_t i = 0; i < DXGI_SHARED_SLOTS; i++) {
        HRESULT hr = ID3D11Device_CreateTexture2D(r->d3d_device, &td, NULL, &r->dxgi_tex[i]);
        if (FAILED(hr) || !r->dxgi_tex[i]) {
            set_error(error, error_size, "D3D11 shared texture creation failed (0x%08lX)", (unsigned long)hr);
            goto fail;
        }
        IDXGIResource1 *res1 = NULL;
        hr = ID3D11Texture2D_QueryInterface(r->dxgi_tex[i], &kIID_IDXGIResource1, (void **)&res1);
        if (FAILED(hr) || !res1) {
            set_error(error, error_size, "IDXGIResource1 query failed (0x%08lX)", (unsigned long)hr);
            goto fail;
        }
        hr = IDXGIResource1_CreateSharedHandle(res1, NULL,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &r->dxgi_handles[i]);
        IDXGIResource1_Release(res1);
        if (FAILED(hr) || !r->dxgi_handles[i]) {
            set_error(error, error_size, "CreateSharedHandle failed (0x%08lX)", (unsigned long)hr);
            goto fail;
        }

        VkExternalMemoryImageCreateInfo emi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ici.pNext = &emi;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_B8G8R8A8_UNORM;
        ici.extent.width = extent.width;
        ici.extent.height = extent.height;
        ici.extent.depth = 1;
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(r->device, &ici, NULL, &r->swap_images[i]));

        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(r->device, r->swap_images[i], &mr);
        VkMemoryWin32HandlePropertiesKHR hprops = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
        VK_CHECK(r->vk_get_win32_mem_props(r->device,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, r->dxgi_handles[i], &hprops));
        uint32_t mt = find_memory(r, mr.memoryTypeBits & hprops.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = find_memory(r, mr.memoryTypeBits & hprops.memoryTypeBits, 0);
        if (mt == UINT32_MAX) {
            set_error(error, error_size, "No compatible Vulkan memory type for D3D11 shared texture");
            goto fail;
        }
        VkMemoryDedicatedAllocateInfo dai = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
        dai.image = r->swap_images[i];
        VkImportMemoryWin32HandleInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
        imp.pNext = &dai;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        imp.handle = r->dxgi_handles[i];
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.pNext = &imp;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        VK_CHECK(vkAllocateMemory(r->device, &mai, NULL, &r->dxgi_vk_mem[i]));
        VK_CHECK(vkBindImageMemory(r->device, r->swap_images[i], r->dxgi_vk_mem[i], 0));

        (void)ID3D11Device_CreateQuery(r->d3d_device, &qd, &r->dxgi_query[i]);
        r->dxgi_query_pending[i] = 0;
    }

    if (r->overlay &&
        (!game_overlay_vk_set_format(r->overlay, r->swap_format, error, error_size) ||
         !game_overlay_vk_set_targets(r->overlay, r->swap_images, r->swap_count, r->swap_extent, error, error_size)))
        goto fail;
    return 1;
fail:
    dxgi_destroy_targets(r);
    return 0;
}

static int dxgi_create_swapchain(saturn_vk_renderer *r, char *error, size_t error_size)
{
    VkExtent2D extent = { 960u, 720u };
    if (!dxgi_get_client_extent(r, &extent)) {
        int w = 0, h = 0;
        SDL_GetWindowSize(r->window, &w, &h);
        extent.width = (uint32_t)(w > 0 ? w : 960);
        extent.height = (uint32_t)(h > 0 ? h : 720);
    }
    DXGI_SWAP_CHAIN_DESC1 scd;
    memset(&scd, 0, sizeof scd);
    scd.Width = extent.width;
    scd.Height = extent.height;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 3;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scd.Flags = r->dxgi_allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

    HRESULT hr = IDXGIFactory5_CreateSwapChainForHwnd(r->dxgi_factory,
        (IUnknown *)r->d3d_device, r->dxgi_hwnd, &scd, NULL, NULL, &r->dxgi_swapchain);
    if (FAILED(hr) || !r->dxgi_swapchain) {
        set_error(error, error_size, "DXGI CreateSwapChainForHwnd failed (0x%08lX)", (unsigned long)hr);
        return 0;
    }
    IDXGIFactory5_MakeWindowAssociation(r->dxgi_factory, r->dxgi_hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (!dxgi_create_targets(r, extent, error, error_size)) return 0;
    fprintf(stderr, "[video] presentation dxgi-flip-discard (zero-copy D3D11 bridge), tearing=%d, %ux%u\n",
            r->dxgi_allow_tearing, extent.width, extent.height);
    return 1;
}

static int dxgi_resize_swapchain(saturn_vk_renderer *r, VkExtent2D extent,
                                 char *error, size_t error_size)
{
    vkDeviceWaitIdle(r->device);
    dxgi_destroy_targets(r);
    ID3D11DeviceContext_ClearState(r->d3d_ctx);
    ID3D11DeviceContext_Flush(r->d3d_ctx);
    HRESULT hr = IDXGISwapChain1_ResizeBuffers(r->dxgi_swapchain, 0,
        extent.width, extent.height, DXGI_FORMAT_UNKNOWN,
        r->dxgi_allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    if (FAILED(hr)) {
        set_error(error, error_size, "DXGI ResizeBuffers failed (0x%08lX)", (unsigned long)hr);
        return 0;
    }
    return dxgi_create_targets(r, extent, error, error_size);
}
#endif

static void destroy_swapchain(saturn_vk_renderer *r)
{
    if(r->overlay)game_overlay_vk_clear_targets(r->overlay);
    if(r->present_ready)for(uint32_t i=0;i<r->swap_count;i++)
        if(r->present_ready[i])vkDestroySemaphore(r->device,r->present_ready[i],NULL);
    free(r->present_ready);r->present_ready=NULL;
    free(r->swap_images); r->swap_images = NULL; r->swap_count = 0;
    if (r->swapchain) vkDestroySwapchainKHR(r->device, r->swapchain, NULL);
    r->swapchain = VK_NULL_HANDLE;
}

static int create_swapchain(saturn_vk_renderer *r, char *error, size_t error_size)
{
    VkSurfaceCapabilitiesKHR caps;
    uint32_t fn = 0, pn = 0;
    VkSurfaceFormatKHR *formats = NULL;
    VkPresentModeKHR *modes = NULL;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(r->physical, r->surface, &caps));
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(r->physical, r->surface, &fn, NULL));
    formats = fn ? malloc((size_t)fn * sizeof *formats) : NULL;
    if (!formats) { set_error(error, error_size, "Vulkan surface has no formats"); goto fail; }
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(r->physical, r->surface, &fn, formats));
    VkSurfaceFormatKHR chosen = formats[0];
    for (uint32_t i = 0; i < fn; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) chosen = formats[i];
    free(formats); formats = NULL;

    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(r->physical, r->surface, &pn, NULL));
    modes = pn ? malloc((size_t)pn * sizeof *modes) : NULL;
    if (!modes) { set_error(error, error_size, "Vulkan surface has no present modes"); goto fail; }
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(r->physical, r->surface, &pn, modes));
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    int immediate=0,mailbox=0;
    for(uint32_t i=0;i<pn;i++){immediate|=modes[i]==VK_PRESENT_MODE_IMMEDIATE_KHR;mailbox|=modes[i]==VK_PRESENT_MODE_MAILBOX_KHR;}
    /* Mailbox displays complete images without queuing several old pictures.
     * Keep a nonblocking fallback for hosts without mailbox support. */
    const char *requested=getenv("SATURN_PRESENT_MODE");
    if(requested && !strcmp(requested,"fifo")) mode=VK_PRESENT_MODE_FIFO_KHR;
    else {
        if(immediate)mode=VK_PRESENT_MODE_IMMEDIATE_KHR;
        if(mailbox && (!requested || strcmp(requested,"immediate")))mode=VK_PRESENT_MODE_MAILBOX_KHR;
    }
    free(modes); modes = NULL;

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        int w = 0, h = 0; SDL_Vulkan_GetDrawableSize(r->window, &w, &h);
        extent.width = (uint32_t)(w > 0 ? w : 1); extent.height = (uint32_t)(h > 0 ? h : 1);
        if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
        if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
        if (extent.width > caps.maxImageExtent.width) extent.width = caps.maxImageExtent.width;
        if (extent.height > caps.maxImageExtent.height) extent.height = caps.maxImageExtent.height;
    }
    uint32_t count = caps.minImageCount + 1u;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = r->surface; ci.minImageCount = count;
    ci.imageFormat = chosen.format; ci.imageColorSpace = chosen.colorSpace;
    ci.imageExtent = extent; ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                      ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                      : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = mode; ci.clipped = VK_TRUE;
    VK_CHECK(vkCreateSwapchainKHR(r->device, &ci, NULL, &r->swapchain));
    r->swap_format = chosen.format; r->swap_extent = extent;
    VK_CHECK(vkGetSwapchainImagesKHR(r->device, r->swapchain, &r->swap_count, NULL));
    r->swap_images = malloc((size_t)r->swap_count * sizeof *r->swap_images);
    if (!r->swap_images) { set_error(error, error_size, "out of memory"); goto fail; }
    VK_CHECK(vkGetSwapchainImagesKHR(r->device, r->swapchain, &r->swap_count, r->swap_images));
    /* A submit fence does not guarantee that presentation consumed its
     * semaphore. Reacquiring this image does: use one semaphore per image.
     * https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html */
    r->present_ready=calloc(r->swap_count,sizeof *r->present_ready);
    if(!r->present_ready){set_error(error,error_size,"out of memory");goto fail;}
    VkSemaphoreCreateInfo semaphore={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for(uint32_t i=0;i<r->swap_count;i++)VK_CHECK(vkCreateSemaphore(r->device,&semaphore,NULL,&r->present_ready[i]));
    if(r->overlay &&
       (!game_overlay_vk_set_format(r->overlay,r->swap_format,error,error_size) ||
        !game_overlay_vk_set_targets(r->overlay,r->swap_images,r->swap_count,r->swap_extent,error,error_size)))goto fail;
    fprintf(stderr,"[video] presentation %s, %u images, per-image synchronization\n",
        mode==VK_PRESENT_MODE_MAILBOX_KHR?"mailbox":mode==VK_PRESENT_MODE_IMMEDIATE_KHR?"immediate":"fifo",r->swap_count);
    return 1;
fail:
    free(formats); free(modes); destroy_swapchain(r); return 0;
}

static unsigned char *load_shader(const char *name, size_t *size)
{
    char path[1024]; FILE *f = NULL;
    char *base = SDL_GetBasePath();
    if (base) {
        snprintf(path, sizeof path, "%sshaders\\%s", base, name);
        f = fopen(path, "rb"); SDL_free(base);
    }
    if (!f) { snprintf(path, sizeof path, "runner\\shaders\\%s", name); f = fopen(path, "rb"); }
    if (!f) { snprintf(path, sizeof path, "shaders\\%s", name); f = fopen(path, "rb"); }
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    if (n <= 0 || (n & 3)) { fclose(f); return NULL; }
    unsigned char *data = malloc((size_t)n);
    if (!data || fread(data, 1, (size_t)n, f) != (size_t)n) { free(data); fclose(f); return NULL; }
    fclose(f); *size = (size_t)n; return data;
}

static VkShaderModule shader_module(saturn_vk_renderer *r, const char *name,
                                    char *error, size_t error_size)
{
    size_t size = 0; unsigned char *data = load_shader(name, &size);
    if (!data) { set_error(error, error_size, "cannot load Vulkan shader %s", name); return VK_NULL_HANDLE; }
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = size; ci.pCode = (const uint32_t *)data;
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult vr = vkCreateShaderModule(r->device, &ci, NULL, &m);
    free(data);
    if (vr != VK_SUCCESS) set_error(error, error_size, "vkCreateShaderModule(%s) failed (%d)", name, (int)vr);
    return m;
}

static int create_compute(saturn_vk_renderer *r, const char *name, VkPipelineLayout layout,VkPipeline *out,
                          char *error, size_t error_size)
{
    VkShaderModule sm = shader_module(r, name, error, error_size);
    if (!sm) return 0;
    VkPipelineShaderStageCreateInfo ss = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    ss.stage = VK_SHADER_STAGE_COMPUTE_BIT; ss.module = sm; ss.pName = "main";
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage = ss; ci.layout = layout;
    VkResult vr = vkCreateComputePipelines(r->device, VK_NULL_HANDLE, 1, &ci, NULL, out);
    vkDestroyShaderModule(r->device, sm, NULL);
    if (vr != VK_SUCCESS) { set_error(error, error_size, "compute pipeline %s failed (%d)", name, (int)vr); return 0; }
    return 1;
}

static int queue_vdp1(void *userdata, const saturn_vk_vdp1_op *op)
{
    saturn_vk_renderer *r = userdata;
    if (r->pending_count >= MAX_VDP1_OPS) {
        if (!r->queue_overflow_reported) {
            fprintf(stderr, "[vulkan] VDP1 operation queue overflow (%u)\n", MAX_VDP1_OPS);
            r->queue_overflow_reported = 1;
        }
        return 0;
    }
    if (r->pending_count == r->pending_cap) {
        uint32_t cap = r->pending_cap ? r->pending_cap * 2u : 4096u;
        if (cap > MAX_VDP1_OPS) cap = MAX_VDP1_OPS;
        void *p = realloc(r->pending, (size_t)cap * sizeof *r->pending);
        if (!p) return 0;
        r->pending = p; r->pending_cap = cap;
    }
    if (r->interpolate || quality_active(r) || getenv("SATURN_GEOMETRY_CAPTURE")) {
        unsigned b=op->target&1;
        r->geometry_revision[b]=++r->command_revision;
        if(!r->geometry[b])r->geometry[b]=malloc(8192*sizeof(*op));
        if(op->kind==SATURN_VK_VDP1_ERASE)r->geometry_count[b]=0;
        if(r->geometry[b] && r->geometry_count[b]<8192)
            r->geometry[b][r->geometry_count[b]++]=*op;
    }
    r->pending[r->pending_count++] = *op;
    return 1;
}

static void reset_vdp1(void *userdata) { (void)userdata; }

saturn_vk_renderer *saturn_vk_create_with_gpu(SDL_Window *window, saturn *s,
                                              int gpu_preference,
                                              char *error, size_t error_size)
{
    saturn_vk_renderer *r = calloc(1, sizeof *r);
    uint32_t ext_count = 0;
    const char **extensions = NULL;
    VkShaderModule unused = VK_NULL_HANDLE;
    (void)unused;
    if (!r) { set_error(error, error_size, "out of memory"); return NULL; }
    r->window = window; r->system = s;

    if (!SDL_Vulkan_GetInstanceExtensions(window, &ext_count, NULL) || !ext_count) {
        set_error(error, error_size, "SDL Vulkan extensions: %s", SDL_GetError()); goto fail;
    }
    extensions = malloc((size_t)ext_count * sizeof *extensions);
    if (!extensions || !SDL_Vulkan_GetInstanceExtensions(window, &ext_count, extensions)) {
        set_error(error, error_size, "SDL Vulkan extensions: %s", SDL_GetError()); goto fail;
    }
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "SaturnRecomp"; app.applicationVersion = VK_MAKE_VERSION(1,0,0);
    app.pEngineName = "SaturnRecomp Vulkan"; app.engineVersion = VK_MAKE_VERSION(1,0,0);
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app; ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = extensions;
    VK_CHECK(vkCreateInstance(&ici, NULL, &r->instance));
    free(extensions); extensions = NULL;
    if (!SDL_Vulkan_CreateSurface(window, r->instance, &r->surface)) {
        set_error(error, error_size, "SDL_Vulkan_CreateSurface: %s", SDL_GetError()); goto fail;
    }
    if (!choose_device(r, gpu_preference, error, error_size)) goto fail;

#ifdef _WIN32
    {
        const char *dxgi_env = getenv("SATURN_VK_DXGI");
        int want_dxgi = (r->device_type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                         r->device_vendor_id == 0x8086u);
        if (dxgi_env && *dxgi_env) want_dxgi = strcmp(dxgi_env, "0") != 0;
        if (want_dxgi &&
            has_device_extension(r->physical, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
            dxgi_init_device(r)) {
            r->use_dxgi = 1;
            /* Release the Vulkan WSI surface before DXGI claims the HWND. */
            if (r->surface) {
                vkDestroySurfaceKHR(r->instance, r->surface, NULL);
                r->surface = VK_NULL_HANDLE;
            }
        }
    }
#endif

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = r->queue_family; qci.queueCount = 1; qci.pQueuePriorities = &priority;
    const char *dev_ext[2];
    uint32_t dev_ext_count = 0;
#ifdef _WIN32
    if (r->use_dxgi) {
        dev_ext[dev_ext_count++] = VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
    } else
#endif
    {
        dev_ext[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    }
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = dev_ext_count; dci.ppEnabledExtensionNames = dev_ext;
    VK_CHECK(vkCreateDevice(r->physical, &dci, NULL, &r->device));
    vkGetDeviceQueue(r->device, r->queue_family, 0, &r->queue);
#ifdef _WIN32
    if (r->use_dxgi) {
        r->vk_get_win32_mem_props = (PFN_vkGetMemoryWin32HandlePropertiesKHR)
            vkGetDeviceProcAddr(r->device, "vkGetMemoryWin32HandlePropertiesKHR");
        if (!dxgi_create_swapchain(r, error, error_size)) goto fail;
    } else
#endif
    {
        if (!create_swapchain(r, error, error_size)) goto fail;
    }

    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = r->queue_family; pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VK_CHECK(vkCreateCommandPool(r->device, &pci, NULL, &r->command_pool));
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = r->command_pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(r->device, &cai, &r->command));
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VK_CHECK(vkCreateSemaphore(r->device, &sci, NULL, &r->acquired));
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VK_CHECK(vkCreateFence(r->device, &fci, NULL, &r->fence));

    if (!make_buffer(r,&r->v1ram,VDP1_VRAM_SZ,error,error_size) ||
        !make_buffer(r,&r->v2ram,VDP2_VRAM_SZ*3u,error,error_size) ||
        !make_buffer(r,&r->cram,CRAM_SIZE*3u,error,error_size) ||
        !make_buffer(r,&r->params,PARAM_WORDS*4u,error,error_size) ||
        !make_buffer(r,&r->ops,(VkDeviceSize)MAX_VDP1_OPS*sizeof(saturn_vk_vdp1_op),error,error_size) ||
        !make_buffer(r,&r->fb,(VkDeviceSize)FB_PIXELS*2u*4u,error,error_size) ||
        !make_buffer(r,&r->mesh,(VkDeviceSize)FB_PIXELS*2u*4u,error,error_size) ||
        !make_buffer(r,&r->tile_headers,(VkDeviceSize)VDP1_TILES*2u*4u,error,error_size) ||
        !make_buffer(r,&r->tile_refs,(VkDeviceSize)MAX_TILE_REFS*4u,error,error_size)) goto fail;
    upload_cpu_framebuffers(r,s);

    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType=VK_IMAGE_TYPE_2D;ii.format=VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width=704;ii.extent.height=512;ii.extent.depth=1;ii.mipLevels=1;ii.arrayLayers=1;
    ii.samples=VK_SAMPLE_COUNT_1_BIT;ii.tiling=VK_IMAGE_TILING_OPTIMAL;
    ii.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;ii.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(r->device,&ii,NULL,&r->output));
    VkMemoryRequirements imr;vkGetImageMemoryRequirements(r->device,r->output,&imr);
    uint32_t imt=find_memory(r,imr.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if(imt==UINT32_MAX)imt=find_memory(r,imr.memoryTypeBits,0);
    VkMemoryAllocateInfo iai={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};iai.allocationSize=imr.size;iai.memoryTypeIndex=imt;
    VK_CHECK(vkAllocateMemory(r->device,&iai,NULL,&r->output_memory));
    VK_CHECK(vkBindImageMemory(r->device,r->output,r->output_memory,0));
    VkImageViewCreateInfo vi={VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=r->output;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=ii.format;
    vi.subresourceRange.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;vi.subresourceRange.levelCount=1;vi.subresourceRange.layerCount=1;
    VK_CHECK(vkCreateImageView(r->device,&vi,NULL,&r->output_view));

    VkDescriptorSetLayoutBinding bindings[10]; memset(bindings,0,sizeof bindings);
    for(uint32_t i=0;i<10;i++){bindings[i].binding=i;bindings[i].descriptorCount=1;bindings[i].descriptorType=i==7?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;bindings[i].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;}
    VkDescriptorSetLayoutCreateInfo dl={VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};dl.bindingCount=10;dl.pBindings=bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(r->device,&dl,NULL,&r->desc_layout));
    VkPipelineLayoutCreateInfo pl={VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};pl.setLayoutCount=1;pl.pSetLayouts=&r->desc_layout;
    VK_CHECK(vkCreatePipelineLayout(r->device,&pl,NULL,&r->pipeline_layout));
    VkDescriptorPoolSize ps[2]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,27},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3}};
    VkDescriptorPoolCreateInfo dp={VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};dp.maxSets=3;dp.poolSizeCount=2;dp.pPoolSizes=ps;
    VK_CHECK(vkCreateDescriptorPool(r->device,&dp,NULL,&r->desc_pool));
    VkDescriptorSetAllocateInfo da={VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};da.descriptorPool=r->desc_pool;da.descriptorSetCount=1;da.pSetLayouts=&r->desc_layout;
    VK_CHECK(vkAllocateDescriptorSets(r->device,&da,&r->desc_set));
    vkbuf *bufs[9]={&r->v1ram,&r->v2ram,&r->cram,&r->params,&r->ops,&r->fb,&r->mesh,&r->tile_headers,&r->tile_refs};
    const uint32_t bindno[9]={0,1,2,3,4,5,6,8,9};
    VkDescriptorBufferInfo dbi[9];VkWriteDescriptorSet wr[10];memset(wr,0,sizeof wr);
    for(uint32_t i=0;i<7;i++){dbi[i].buffer=bufs[i]->buffer;dbi[i].offset=0;dbi[i].range=bufs[i]->size;wr[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;wr[i].dstSet=r->desc_set;wr[i].dstBinding=i;wr[i].descriptorCount=1;wr[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;wr[i].pBufferInfo=&dbi[i];}
    for(uint32_t i=7;i<9;i++){dbi[i].buffer=bufs[i]->buffer;dbi[i].offset=0;dbi[i].range=bufs[i]->size;wr[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;wr[i].dstSet=r->desc_set;wr[i].dstBinding=bindno[i];wr[i].descriptorCount=1;wr[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;wr[i].pBufferInfo=&dbi[i];}
    VkDescriptorImageInfo di={VK_NULL_HANDLE,r->output_view,VK_IMAGE_LAYOUT_GENERAL};wr[9].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;wr[9].dstSet=r->desc_set;wr[9].dstBinding=7;wr[9].descriptorCount=1;wr[9].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;wr[9].pImageInfo=&di;
    vkUpdateDescriptorSets(r->device,10,wr,0,NULL);
    if(!create_compute(r,"vdp1.comp.spv",r->pipeline_layout,&r->vdp1_pipeline,error,error_size)||!create_compute(r,"vdp2.comp.spv",r->pipeline_layout,&r->vdp2_pipeline,error,error_size))goto fail;

    saturn_vdp1_gpu_sink sink={r,queue_vdp1,reset_vdp1};vdp1_gpu_bind(s,&sink);
    fprintf(stderr,"[video] Vulkan: %s (VDP1 compute + VDP2 compute + %s)\n",
            r->device_name, saturn_vk_uses_dxgi(r) ? "D3D11/DXGI zero-copy present" : "swapchain");
    return r;
fail:
    free(extensions); saturn_vk_destroy(r); return NULL;
}

static void image_barrier(VkCommandBuffer cb,VkImage image,VkImageLayout oldl,VkImageLayout newl,
                          VkAccessFlags src,VkAccessFlags dst,VkPipelineStageFlags ss,VkPipelineStageFlags ds)
{
    VkImageMemoryBarrier b={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.oldLayout=oldl;b.newLayout=newl;
    b.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.image=image;
    b.subresourceRange.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;b.subresourceRange.levelCount=1;b.subresourceRange.layerCount=1;
    b.srcAccessMask=src;b.dstAccessMask=dst;vkCmdPipelineBarrier(cb,ss,ds,0,0,NULL,0,NULL,1,&b);
}

#include "vulkan_quality.h"

int saturn_vk_render(saturn_vk_renderer *r, saturn *s, int width, int height,
                     char *error, size_t error_size)
{
    if(!r||!r->device)return 0;
    unsigned draw_count=r->replaying?r->picture_count:r->pending_count;
    const saturn_vk_vdp1_op *draw_ops=r->replaying?r->picture_ops:r->pending;
    int enhanced=r->replaying&&quality_active(r);
    int enhanced_geometry=enhanced&&r->history_valid;
    unsigned render_scale=enhanced?quality_scale(r):1u;
    unsigned internal_scale=enhanced?(unsigned)r->quality.internal_scale:1u;
    if(enhanced_geometry&&!draw_count){draw_count=r->history_count;draw_ops=r->history;}
    if(enhanced&&!enhanced_geometry)draw_count=0;
    VkImage output=enhanced?r->quality_output:r->output;
    VkDescriptorSet descriptor=enhanced?(enhanced_geometry?r->quality_desc:r->quality_hold_desc):r->desc_set;
    vkbuf *framebuffer=enhanced_geometry?&r->quality_fb:&r->fb;
    vkbuf *meshbuffer=enhanced_geometry?&r->quality_mesh:&r->mesh;
    if(r->present_pending&&!saturn_vk_present(r,error,error_size))return 0;
    if(width<1)width=320;if(height<1)height=224;if(width>704)width=704;if(height>512)height=512;
    int vk_timing = getenv("SATURN_VK_TIMING") != NULL;
    uint64_t t0 = vk_timing ? SDL_GetPerformanceCounter() : 0, t1 = t0, t2 = t0, t3 = t0;
    VK_CHECK(vkWaitForFences(r->device,1,&r->fence,VK_TRUE,UINT64_MAX));
    if (vk_timing) t1 = SDL_GetPerformanceCounter();
    uint32_t image_index=0;
#ifdef _WIN32
    if (r->use_dxgi) {
        VkExtent2D cur_ext = { 0, 0 };
        if (!dxgi_get_client_extent(r, &cur_ext)) return 1;
        if (cur_ext.width != r->swap_extent.width || cur_ext.height != r->swap_extent.height) {
            if (!dxgi_resize_swapchain(r, cur_ext, error, error_size)) goto fail;
        }
        if (!r->core_only) {
            image_index = r->dxgi_next_idx;
            r->dxgi_next_idx = (r->dxgi_next_idx + 1u) % DXGI_SHARED_SLOTS;
            if (r->dxgi_query[image_index] && r->dxgi_query_pending[image_index]) {
                while (ID3D11DeviceContext_GetData(r->d3d_ctx,
                           (ID3D11Asynchronous *)r->dxgi_query[image_index],
                           NULL, 0, 0) == S_FALSE) {
                    SwitchToThread();
                }
                r->dxgi_query_pending[image_index] = 0;
            }
        }
    } else
#endif
    {
        int dw=0,dh=0;SDL_Vulkan_GetDrawableSize(r->window,&dw,&dh);
        if(dw<=0||dh<=0)return 1;
        if((uint32_t)dw!=r->swap_extent.width||(uint32_t)dh!=r->swap_extent.height){vkDeviceWaitIdle(r->device);destroy_swapchain(r);if(!create_swapchain(r,error,error_size))goto fail;}
        if(!r->core_only) { VkResult ar=vkAcquireNextImageKHR(r->device,r->swapchain,UINT64_MAX,r->acquired,VK_NULL_HANDLE,&image_index);
        if(ar==VK_ERROR_OUT_OF_DATE_KHR){vkDeviceWaitIdle(r->device);destroy_swapchain(r);return create_swapchain(r,error,error_size);}if(ar!=VK_SUCCESS&&ar!=VK_SUBOPTIMAL_KHR){set_error(error,error_size,"vkAcquireNextImageKHR failed (%d)",(int)ar);goto fail;} }
    }
    if (vk_timing) t2 = SDL_GetPerformanceCounter();

    /* Generated pictures reuse the canonical field's immutable VRAM upload.
     * The field worker writes guest RAM, never these GPU input buffers. */
    if(!r->replaying) {
        memcpy(r->v1ram.map,s->vdp1_vram,VDP1_VRAM_SZ);memcpy(r->v2ram.map,s->vdp2_vram,VDP2_VRAM_SZ);memcpy(r->cram.map,s->cram,CRAM_SIZE);
        if(r->interpolate || quality_active(r) || getenv("SATURN_GEOMETRY_CAPTURE")) {
            unsigned touched=0,cleared=0;
            for(unsigned i=0;i<draw_count;i++) {
                unsigned bit=1u<<(draw_ops[i].target&1u);
                touched|=bit;
                if(draw_ops[i].kind==SATURN_VK_VDP1_ERASE)cleared|=bit;
            }
            for(unsigned b=0;b<2;b++)if(touched&(1u<<b)) {
                if(!r->geometry_vram[b])r->geometry_vram[b]=malloc(VDP1_VRAM_SZ);
                if(!r->geometry_vram[b]){set_error(error,error_size,"VDP1 material history allocation failed");goto fail;}
                /* The persistent framebuffer owns the texture, CLUT and
                 * Gouraud data from this draw submission. Live VRAM may be
                 * overwritten before that buffer is displayed. A partial
                 * draw spanning submissions cannot use one material image;
                 * hold its native framebuffer until a new clear/redraw. */
                memcpy(r->geometry_vram[b],s->vdp1_vram,VDP1_VRAM_SZ);
                r->geometry_material_valid[b]=(cleared&(1u<<b))!=0;
            }
        }
    } else if(r->picture_vram_pending) {
        memcpy(r->v1ram.map,r->picture_vram,VDP1_VRAM_SZ);
        r->picture_vram_pending=0;
    }
    uint32_t *rp=r->params.map;for(uint32_t i=0;i<256;i++)rp[i]=s->vdp2_reg[i];rp[256]=(uint32_t)width;rp[257]=(uint32_t)height;rp[258]=(uint32_t)(s->fb_draw^1);rp[259]=draw_count;rp[260]=s->layer_mask?s->layer_mask:0x3fu;rp[261]=getenv("SATURN_VK_VDP1_ONLY")?1u:0u;vcell_gpu_params(s,rp);rp[266]=(r->quality.mesh_transparency||getenv("SATURN_MESHBLEND"))?1u:0u;
    rp[267]=0;rp[268]=0;
    rp[269]=render_scale;rp[270]=enhanced_geometry?render_scale:1u;
    rp[271]=enhanced?(uint32_t)r->quality.texture_filter:0u;
    if(r->replaying && r->rotation_pair) {
        /* Both mapping endpoints belong to the same source-picture pair.
         * Live VRAM can already contain next field's rotation table while
         * VDP1 still displays the held picture. Texture sampling stays live. */
        if(r->rotation_upload_pending) {
            memcpy((uint8_t*)r->v2ram.map+VDP2_VRAM_SZ,r->rotation_previous,VDP2_VRAM_SZ);
            memcpy((uint8_t*)r->v2ram.map+VDP2_VRAM_SZ*2u,r->rotation_history,VDP2_VRAM_SZ);
            memcpy((uint8_t*)r->cram.map+CRAM_SIZE,r->cram_previous,CRAM_SIZE);
            memcpy((uint8_t*)r->cram.map+CRAM_SIZE*2u,r->cram_history,CRAM_SIZE);
            r->rotation_upload_pending=0;
        }
        for(unsigned i=0;i<256;i++){rp[272+i]=r->previous_regs[i];rp[528+i]=r->rotation_regs[i];}
        memcpy(&rp[267],&r->picture_alpha,4);rp[268]=1;
    }
    memcpy(r->ops.map,draw_ops,(size_t)draw_count*sizeof *draw_ops);
    if(!build_tiles(r,draw_ops,draw_count,error,error_size))goto fail;
    uint32_t *gf=r->fb.map;

    int x0=0,y0=0,x1=(int)r->swap_extent.width,y1=(int)r->swap_extent.height;
    int use_display_post=!r->core_only&&display_post_active(r);
    if(!r->core_only) {
        compute_present_rect((int)r->swap_extent.width,(int)r->swap_extent.height,width,height,r->quality.aspect_mode,&x0,&y0,&x1,&y1);
    }
    if(use_display_post) {
        int vp_w=x1-x0,vp_h=y1-y0;
        VkImageView src_view=(enhanced&&(r->quality.antialiasing||r->quality.model_smoothing))?r->resolved_view:(enhanced?r->quality_view:r->output_view);
        if(!present_resources(r,vp_w,vp_h,error,error_size))goto fail;
        if(r->present_bound_src!=src_view) {
            VkDescriptorImageInfo pimgs[2]={{VK_NULL_HANDLE,src_view,VK_IMAGE_LAYOUT_GENERAL},{VK_NULL_HANDLE,r->present_view,VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet pwr[2];memset(pwr,0,sizeof pwr);
            for(unsigned i=0;i<2;i++){pwr[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;pwr[i].dstSet=r->present_desc;pwr[i].dstBinding=i;pwr[i].descriptorCount=1;pwr[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;pwr[i].pImageInfo=&pimgs[i];}
            vkUpdateDescriptorSets(r->device,2,pwr,0,NULL);
            r->present_bound_src=src_view;
        }
    }

    VK_CHECK(vkResetFences(r->device,1,&r->fence));VK_CHECK(vkResetCommandBuffer(r->command,0));
    VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;VK_CHECK(vkBeginCommandBuffer(r->command,&bi));
    int output_ready=enhanced?r->quality_ready:r->output_ready;
    if(enhanced&&!r->quality_ready) {
        vkCmdFillBuffer(r->command,r->quality_fb.buffer,0,VK_WHOLE_SIZE,0);
        vkCmdFillBuffer(r->command,r->quality_mesh.buffer,0,VK_WHOLE_SIZE,0);
        VkMemoryBarrier initialized={VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        initialized.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        initialized.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(r->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&initialized,0,NULL,0,NULL);
    }
    /* When running enhanced presentation without interpolation, the core_only
     * pass only needs to update the canonical 1x VDP1 framebuffer; its 1x VDP2
     * scanout image is never displayed unless diagnostic capture is enabled. */
    int skip_core_vdp2 = r->core_only && quality_active(r) && !r->interpolate &&
                         !getenv("SATURN_VK_CAPTURE");
    if (!skip_core_vdp2) {
        image_barrier(r->command,output,output_ready?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL,0,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        if(enhanced)r->quality_ready=1;else r->output_ready=1;
    }
    vkCmdBindDescriptorSets(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->pipeline_layout,0,1,&descriptor,0,NULL);
    vkCmdBindPipeline(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->vdp1_pipeline);
    unsigned v1scale=enhanced_geometry?render_scale:1u;
    /* Bound VDP1 dispatch to the actual area touched by draw_ops (plus display
     * size) so 320x224 games at 4x do not shade ~45% off-screen framebuffer pixels. */
    int v1_max_x = width < 512 ? width : 512;
    int v1_max_y = height < 256 ? height : 256;
    for (unsigned i = 0; i < draw_count; i++) {
        int bx0, by0, bx1, by1;
        if (op_bounds(&draw_ops[i], &bx0, &by0, &bx1, &by1)) {
            if (bx1 + 1 > v1_max_x) v1_max_x = bx1 + 1;
            if (by1 + 1 > v1_max_y) v1_max_y = by1 + 1;
        }
    }
    if (v1_max_x > 512) v1_max_x = 512;
    if (v1_max_y > 256) v1_max_y = 256;
    if (draw_count > 0 || !r->core_only)
        vkCmdDispatch(r->command, ((uint32_t)v1_max_x * v1scale + 7u) / 8u, ((uint32_t)v1_max_y * v1scale + 7u) / 8u, 1);
    VkBufferMemoryBarrier bb[2];memset(bb,0,sizeof bb);for(int i=0;i<2;i++){bb[i].sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;bb[i].srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;bb[i].dstAccessMask=VK_ACCESS_SHADER_READ_BIT;bb[i].srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;bb[i].dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;bb[i].buffer=i?meshbuffer->buffer:framebuffer->buffer;bb[i].size=VK_WHOLE_SIZE;}
    vkCmdPipelineBarrier(r->command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,NULL,2,bb,0,NULL);
    if(r->core_only && r->interpolate) {
        for(int i=0;i<2;i++){bb[i].srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;bb[i].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;}
        vkCmdPipelineBarrier(r->command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,2,bb,0,NULL);
        VkBufferCopy copy={0,0,r->fb.size};vkCmdCopyBuffer(r->command,r->fb.buffer,r->saved_fb.buffer,1,&copy);
        copy.size=r->mesh.size;vkCmdCopyBuffer(r->command,r->mesh.buffer,r->saved_mesh.buffer,1,&copy);
        VkMemoryBarrier ready={VK_STRUCTURE_TYPE_MEMORY_BARRIER};ready.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;ready.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(r->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&ready,0,NULL,0,NULL);
    }
    /* Keep the canonical composite available for diagnostic readback. */
    if (!skip_core_vdp2) {
        vkCmdBindPipeline(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->vdp2_pipeline);
        vkCmdDispatch(r->command,((uint32_t)width*render_scale+7u)/8u,((uint32_t)height*render_scale+7u)/8u,1);
    }
    if(r->replaying && r->interpolate && !enhanced) {
        for(int i=0;i<2;i++){bb[i].srcAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;bb[i].dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;}
        vkCmdPipelineBarrier(r->command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,2,bb,0,NULL);
        VkBufferCopy copy={0,0,r->fb.size};vkCmdCopyBuffer(r->command,r->saved_fb.buffer,r->fb.buffer,1,&copy);
        copy.size=r->mesh.size;vkCmdCopyBuffer(r->command,r->saved_mesh.buffer,r->mesh.buffer,1,&copy);
        for(int i=0;i<2;i++){bb[i].srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;bb[i].dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;}
        vkCmdPipelineBarrier(r->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,NULL,2,bb,0,NULL);
    }
    if(enhanced&&(r->quality.antialiasing||r->quality.model_smoothing)) {
        image_barrier(r->command,r->quality_output,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        image_barrier(r->command,r->quality_resolved,r->resolved_ready?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL,0,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        r->resolved_ready=1;
        int32_t post[12]={width*(int)render_scale,height*(int)render_scale,width*(int)internal_scale,height*(int)internal_scale,r->quality.antialiasing,0,0,0,0,0,width,height};
        vkCmdBindPipeline(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->post_pipeline);
        vkCmdBindDescriptorSets(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->post_layout,0,1,&r->post_desc,0,NULL);
        vkCmdPushConstants(r->command,r->post_layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof post,post);
        vkCmdDispatch(r->command,((unsigned)post[2]+7u)/8u,((unsigned)post[3]+7u)/8u,1);
        output=r->quality_resolved;
    }
    r->presented_output=output;r->presented_width=width*(int)internal_scale;r->presented_height=height*(int)internal_scale;
    if(!r->core_only) {
    VkImage blit_src=output;
    int blit_w=width*(int)internal_scale,blit_h=height*(int)internal_scale;
    VkFilter blit_filter=(r->quality.present_filter==2)?VK_FILTER_LINEAR:VK_FILTER_NEAREST;
    if(use_display_post) {
        int vp_w=x1-x0,vp_h=y1-y0;
        image_barrier(r->command,output,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        image_barrier(r->command,r->present_output,r->present_output_ready?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL,0,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        r->present_output_ready=1;
        int32_t post[12]={blit_w,blit_h,vp_w,vp_h,0,1,r->quality.present_filter,r->quality.pixel_upscaler,r->quality.crt_mode,r->quality.color_mode,width,height};
        vkCmdBindPipeline(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->post_pipeline);
        vkCmdBindDescriptorSets(r->command,VK_PIPELINE_BIND_POINT_COMPUTE,r->post_layout,0,1,&r->present_desc,0,NULL);
        vkCmdPushConstants(r->command,r->post_layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof post,post);
        vkCmdDispatch(r->command,((unsigned)vp_w+7u)/8u,((unsigned)vp_h+7u)/8u,1);
        blit_src=r->present_output;blit_w=vp_w;blit_h=vp_h;blit_filter=VK_FILTER_NEAREST;
    }
    image_barrier(r->command,blit_src,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
    image_barrier(r->command,r->swap_images[image_index],VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue black={{0,0,0,1}};VkImageSubresourceRange sr={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};vkCmdClearColorImage(r->command,r->swap_images[image_index],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&black,1,&sr);
    VkImageBlit bl={0};bl.srcSubresource.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;bl.srcSubresource.layerCount=1;bl.srcOffsets[1].x=blit_w;bl.srcOffsets[1].y=blit_h;bl.srcOffsets[1].z=1;bl.dstSubresource.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;bl.dstSubresource.layerCount=1;bl.dstOffsets[0].x=x0;bl.dstOffsets[0].y=y0;bl.dstOffsets[1].x=x1;bl.dstOffsets[1].y=y1;bl.dstOffsets[1].z=1;
    vkCmdBlitImage(r->command,blit_src,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,r->swap_images[image_index],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&bl,blit_filter);
    image_barrier(r->command,blit_src,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    int drew_overlay = 0;
    if(r->overlay&&r->overlay_draw&&r->overlay_draw->command_count) {
        if(!game_overlay_vk_record(r->overlay,r->command,image_index,r->overlay_draw,error,error_size))goto fail;
        drew_overlay = 1;
    }
#ifdef _WIN32
    if (r->use_dxgi) {
        /* Release shared D3D11 image to external ownership in GENERAL layout so
         * Intel resolves any auxiliary CCS compression and flushes writes before
         * D3D11 CopyResource reads the surface. */
        VkImageMemoryBarrier eb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        eb.oldLayout = drew_overlay ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        eb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        eb.srcQueueFamilyIndex = r->queue_family;
        eb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        eb.image = r->swap_images[image_index];
        eb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        eb.subresourceRange.levelCount = 1;
        eb.subresourceRange.layerCount = 1;
        eb.srcAccessMask = drew_overlay ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
        eb.dstAccessMask = 0;
        vkCmdPipelineBarrier(r->command,
            drew_overlay ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &eb);
    } else
#endif
    if (drew_overlay) {
        image_barrier(r->command,r->swap_images[image_index],VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,0,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    } else {
        image_barrier(r->command,r->swap_images[image_index],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,VK_ACCESS_TRANSFER_WRITE_BIT,0,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    }
    VK_CHECK(vkEndCommandBuffer(r->command));
    VkPipelineStageFlags waitstage=VK_PIPELINE_STAGE_TRANSFER_BIT;
    int vk_wsi_sync = !r->core_only
#ifdef _WIN32
        && !r->use_dxgi
#endif
        ;
    VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount=vk_wsi_sync?1:0;si.pWaitSemaphores=vk_wsi_sync?&r->acquired:NULL;si.pWaitDstStageMask=vk_wsi_sync?&waitstage:NULL;
    si.commandBufferCount=1;si.pCommandBuffers=&r->command;
    si.signalSemaphoreCount=vk_wsi_sync?1:0;si.pSignalSemaphores=vk_wsi_sync?&r->present_ready[image_index]:NULL;
    VK_CHECK(vkQueueSubmit(r->queue,1,&si,r->fence));
    if (vk_timing) {
        t3 = SDL_GetPerformanceCounter();
        double f = (double)SDL_GetPerformanceFrequency() / 1000.0;
        double tot = (double)(t3 - t0) / f;
        if (tot > 14.0) {
            fprintf(stderr, "[vk-slow f%llu enh=%d core=%d ops=%u swap=%ux%u] tot=%.2fms fence=%.2f acq=%.2f rec+sub=%.2f\n",
                    (unsigned long long)s->frames, enhanced, r->core_only, draw_count,
                    r->swap_extent.width, r->swap_extent.height,
                    tot, (double)(t1 - t0) / f, (double)(t2 - t1) / f, (double)(t3 - t2) / f);
        }
    }
    /* Do not serialize the host on the GPU here. The emulated machine writes
     * its own RAM/VRAM while this submission consumes the renderer's upload
     * buffers, so the next Saturn field can execute in parallel with this
     * field's compute and presentation. The fence at the start of the next
     * upload protects every mapped Vulkan buffer before it is reused. Debug
     * readback is the sole exception and waits explicitly below. */
    if(!r->replaying && getenv("SATURN_VKLOG") && (r->pending_count || (s->frames % 60u)==0u)) {
        VK_CHECK(vkWaitForFences(r->device,1,&r->fence,VK_TRUE,UINT64_MAX));
        uint32_t nq=0,nl=0,ne=0,n0=0,n1=0;
        for(uint32_t i=0;i<r->pending_count;i++){nq+=r->pending[i].kind==SATURN_VK_VDP1_QUAD;nl+=r->pending[i].kind==SATURN_VK_VDP1_LINE;ne+=r->pending[i].kind==SATURN_VK_VDP1_ERASE;}
        for(uint32_t i=0;i<FB_PIXELS;i++){n0+=gf[i]!=0;n1+=gf[FB_PIXELS+i]!=0;}
        fprintf(stderr,"[vk-vdp1 f%llu] ops=%u q=%u line=%u erase=%u draw=%d display=%d nz=%u,%u\n",(unsigned long long)s->frames,r->pending_count,nq,nl,ne,s->fb_draw,s->fb_draw^1,n0,n1);
        if(r->pending_count){const saturn_vk_vdp1_op *o=&r->pending[0];fprintf(stderr,"[vk-vdp1-op] kind=%u target=%u A=%d,%d B=%d,%d C=%d,%d D=%d,%d tex=%u %ux%u col=%04X pmod=%04X\n",o->kind,o->target,o->xy[0],o->xy[1],o->xy[2],o->xy[3],o->xy[4],o->xy[5],o->xy[6],o->xy[7],o->textured,o->tw,o->th,o->colr,o->pmod);}
    }
    /* Optional local capture for the presentation-only interpolation lab. */
    if(!r->replaying && getenv("SATURN_GEOMETRY_CAPTURE")) {
        const char *root=getenv("SATURN_GEOMETRY_CAPTURE");
        uint64_t start=getenv("SATURN_GEOMETRY_START")?strtoull(getenv("SATURN_GEOMETRY_START"),NULL,0):4500;
        if(s->frames>=start && s->frames<start+12) {
            char path[1024];unsigned b=s->fb_draw^1,n=r->geometry_count[b];FILE *f;
            snprintf(path,sizeof path,"%s-%llu.bin",root,(unsigned long long)s->frames);
            if((f=fopen(path,"wb"))){fwrite(s,sizeof(*s),1,f);fclose(f);}
            snprintf(path,sizeof path,"%s-%llu.ops",root,(unsigned long long)s->frames);
            if((f=fopen(path,"wb"))){fwrite(r->geometry[b],sizeof(*r->geometry[b]),n,f);fclose(f);}
            snprintf(path,sizeof path,"%s-%llu.vram",root,(unsigned long long)s->frames);
            if((f=fopen(path,"wb"))) {
                const uint32_t header[2]={0x31525653u,r->geometry_material_valid[b]};
                fwrite(header,sizeof header,1,f);
                fwrite(r->geometry_vram[b]?r->geometry_vram[b]:s->vdp1_vram,VDP1_VRAM_SZ,1,f);
                fclose(f);
            }
            fprintf(stderr,"[geometry] field %llu: %u displayed operations\n",(unsigned long long)s->frames,n);
        }
    }
    if(!r->replaying)r->pending_count=0;r->present_index=image_index;r->present_pending=!r->core_only;return 1;
fail:
    return 0;
}

int saturn_vk_present(saturn_vk_renderer *r, char *error, size_t error_size)
{
    if(!r||!r->device)return 0;if(!r->present_pending)return 1;
    int timing = getenv("SATURN_VK_TIMING") != NULL;
    uint64_t t0 = timing ? SDL_GetPerformanceCounter() : 0;
#ifdef _WIN32
    if (r->use_dxgi) {
        VkResult fr = vkWaitForFences(r->device, 1, &r->fence, VK_TRUE, UINT64_MAX);
        uint64_t t1 = timing ? SDL_GetPerformanceCounter() : 0;
        r->present_pending = 0;
        if (fr != VK_SUCCESS) {
            set_error(error, error_size, "vkWaitForFences before DXGI present failed (%d)", (int)fr);
            return 0;
        }
        uint32_t idx = r->present_index;
        HRESULT hr = S_OK;
        if (r->dxgi_swapchain && idx < DXGI_SHARED_SLOTS && r->dxgi_tex[idx]) {
            ID3D11Texture2D *bb = NULL;
            hr = IDXGISwapChain1_GetBuffer(r->dxgi_swapchain, 0, &kIID_ID3D11Texture2D, (void **)&bb);
            if (SUCCEEDED(hr) && bb) {
                ID3D11DeviceContext_CopyResource(r->d3d_ctx, (ID3D11Resource *)bb,
                                                 (ID3D11Resource *)r->dxgi_tex[idx]);
                ID3D11Texture2D_Release(bb);
                if (r->dxgi_query[idx]) {
                    ID3D11DeviceContext_End(r->d3d_ctx, (ID3D11Asynchronous *)r->dxgi_query[idx]);
                    r->dxgi_query_pending[idx] = 1;
                }
                hr = IDXGISwapChain1_Present(r->dxgi_swapchain, 0,
                                             r->dxgi_allow_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u);
            }
        }
        if (timing) {
            uint64_t t2 = SDL_GetPerformanceCounter();
            double f = (double)SDL_GetPerformanceFrequency() / 1000.0;
            if ((double)(t2 - t0) / f > 15.0)
                fprintf(stderr, "[dxgi-present-slow] tot=%.2fms fence=%.2f d3d=%.2f hr=0x%08lX\n",
                        (double)(t2 - t0) / f, (double)(t1 - t0) / f, (double)(t2 - t1) / f,
                        (unsigned long)hr);
        }
        return 1;
    }
#endif
    VkPresentInfoKHR pi={VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};pi.waitSemaphoreCount=1;pi.pWaitSemaphores=&r->present_ready[r->present_index];pi.swapchainCount=1;pi.pSwapchains=&r->swapchain;pi.pImageIndices=&r->present_index;
    VkResult pr=vkQueuePresentKHR(r->queue,&pi);r->present_pending=0;
    if (timing) {
        uint64_t t1 = SDL_GetPerformanceCounter();
        double f = (double)SDL_GetPerformanceFrequency() / 1000.0;
        if ((double)(t1 - t0) / f > 15.0)
            fprintf(stderr, "[vk-present-slow] qpresent=%.2fms pr=%d\n",
                    (double)(t1 - t0) / f, (int)pr);
    }
    if(pr==VK_SUCCESS||pr==VK_SUBOPTIMAL_KHR||pr==VK_ERROR_OUT_OF_DATE_KHR)return 1;
    set_error(error,error_size,"vkQueuePresentKHR failed (%d)",(int)pr);return 0;
}

/* Build the real field first without acquiring/presenting a swapchain image.
 * Extra pictures rasterize saved command geometry into a temporary copy of
 * the GPU framebuffer. Restore the exact persistent buffers before returning;
 * neither emulated RAM nor the guest command walker is touched. */
static void free_interpolation_resources(saturn_vk_renderer *r) {
    free_buffer(r,&r->saved_fb);free_buffer(r,&r->saved_mesh);
    free(r->history);r->history=NULL;free(r->blend);r->blend=NULL;
    free(r->history_vram);r->history_vram=NULL;
    free(r->picture_vram);r->picture_vram=NULL;
    free(r->rotation_history);r->rotation_history=NULL;
    free(r->rotation_previous);r->rotation_previous=NULL;
    free(r->cram_history);r->cram_history=NULL;
    free(r->cram_previous);r->cram_previous=NULL;
    r->interpolate=0;
}
int saturn_vk_interpolation_enable(saturn_vk_renderer *r) {
    if(!r)return 0;
    r->history_valid=0;r->rotation_valid=0;r->rotation_pair=0;
    r->geometry_count[0]=r->geometry_count[1]=0;r->history_revision=0;
    r->geometry_stamp=0;r->geometry_span=1;r->geometry_age=0;
    r->geometry_material_valid[0]=r->geometry_material_valid[1]=0;
    if(r->history){r->interpolate=1;return 1;}
    r->history=calloc(8192,sizeof(*r->history));r->blend=calloc(8192,sizeof(*r->blend));
    r->history_vram=malloc(VDP1_VRAM_SZ);
    r->picture_vram=malloc(VDP1_VRAM_SZ);
    r->rotation_history=malloc(VDP2_VRAM_SZ);r->rotation_previous=malloc(VDP2_VRAM_SZ);
    r->cram_history=malloc(CRAM_SIZE);r->cram_previous=malloc(CRAM_SIZE);
    char error[256];
    if(!r->history||!r->blend||!r->history_vram||!r->picture_vram||!r->rotation_history||!r->rotation_previous||!r->cram_history||!r->cram_previous)goto fail;
    if(!make_buffer(r,&r->saved_fb,r->fb.size,error,sizeof error)||!make_buffer(r,&r->saved_mesh,r->mesh.size,error,sizeof error))goto fail;
    r->interpolate=1;return 1;
fail:
    /* A retry must start from an empty allocation set. In particular, a
     * history pointer alone must never make partial initialization succeed. */
    free_interpolation_resources(r);return 0;
}
void saturn_vk_interpolation_disable(saturn_vk_renderer *r) {
    if(r){r->interpolate=0;r->history_valid=0;r->rotation_valid=0;r->rotation_pair=0;}
}
int saturn_vk_interpolation_begin(saturn_vk_renderer *r,saturn *s,int w,int h,char *error,size_t size) {
    r->core_only=1;
    int ok=saturn_vk_render(r,s,w,h,error,size);r->core_only=0;
    if(!ok)return 0;
    unsigned b=s->fb_draw^1,n=r->geometry_count[b];
    const saturn_vk_vdp1_op *cur=r->geometry[b];
    const uint8_t *material=r->geometry_vram[b]?r->geometry_vram[b]:s->vdp1_vram;
    memcpy(r->picture_vram,material,VDP1_VRAM_SZ);
    r->picture_vram_pending=1;
    /* Replaying partial clears or CPU-uploaded framebuffers is unsafe. */
    int sprite_width=w>512?(w+1)/2:w;
    int sprite_height=((s->vdp2_reg[0]&0xc0u)==0xc0u&&!getenv("SATURN_VK_VDP1_ONLY"))?(h+1)/2:h;
    if(sprite_width>512)sprite_width=512;if(sprite_height>256)sprite_height=256;
    int safe=r->geometry_material_valid[b] && n && n<8192 && cur[0].kind==SATURN_VK_VDP1_ERASE &&
        cur[0].xy[0]==0 && cur[0].xy[1]==0 && cur[0].xy[2]>=sprite_width && cur[0].xy[3]>=sprite_height-1;
    for(unsigned i=0;i<n;i++)if(cur[i].kind==SATURN_VK_VDP1_FB_WRITE)safe=0;
    /* New source pictures are identified by the guest's draw operations,
     * not by integer XY differences. Quantized still vertices can belong to
     * a freshly drawn frame and must not change the interpolation cadence. */
    int changed=r->geometry_revision[b]!=r->history_revision;
    r->history_revision=r->geometry_revision[b];
    if(changed || !safe || !r->history_valid || w!=r->history_width || h!=r->history_height) {
    r->rotation_pair=r->interpolate && r->rotation_valid && w==r->history_width && h==r->history_height;
    /* Mode and table changes are scene boundaries, not continuous motion. */
    const unsigned controls[]={0x0e,0x20,0x2a,0x3a,0x3e,0xb0,0xb4,0xb6,0xbc,0xbe};
    for(unsigned i=0;i<sizeof controls/sizeof controls[0];i++)
        if(r->rotation_regs[controls[i]>>1]!=s->vdp2_reg[controls[i]>>1])r->rotation_pair=0;
    if(r->rotation_pair) {
        memcpy(r->rotation_previous,r->rotation_history,VDP2_VRAM_SZ);
        memcpy(r->cram_previous,r->cram_history,CRAM_SIZE);
        memcpy(r->previous_regs,r->rotation_regs,sizeof r->previous_regs);
    }
    if(r->interpolate) {
        memcpy(r->rotation_history,s->vdp2_vram,VDP2_VRAM_SZ);
        memcpy(r->cram_history,s->cram,CRAM_SIZE);
        memcpy(r->rotation_regs,s->vdp2_reg,sizeof r->rotation_regs);
        r->rotation_valid=1;r->rotation_upload_pending=1;
    }
        r->blend_count=0;r->matched=0;
        uint64_t span=s->frames-r->geometry_stamp;
        r->geometry_span=span>=1 && span<=4?(unsigned)span:1;
        r->geometry_stamp=s->frames;
        if(r->interpolate && safe && r->history_valid && w==r->history_width && h==r->history_height) {
            r->matched=geometry_interpolate(r->history,r->history_count,cur,n,0,r->blend);
            for(unsigned i=0;i<n;i++)if(r->blend[i].flip&SATURN_GEOMETRY_FLOAT) {
                if(cur[i].textured && geometry_texture_hash(&cur[i],material)!=geometry_texture_hash(&cur[i],r->history_vram)) {
                    r->blend[i]=cur[i];r->matched--;
                }
            }
            const char *audit=getenv("SATURN_INTERP_AUDIT");
            if(audit && s->frames==6500) {
                char path[1024];FILE *f;
                snprintf(path,sizeof path,"%s-before.ops",audit);
                if((f=fopen(path,"wb"))){fwrite(r->blend,sizeof(*r->blend),n,f);fclose(f);}
                snprintf(path,sizeof path,"%s-current.ops",audit);
                if((f=fopen(path,"wb"))){fwrite(cur,sizeof(*cur),n,f);fclose(f);}
            }
            unsigned repaired=geometry_weld(cur,n,r->blend);
            r->matched=0;
            for(unsigned i=0;i<n;i++)
                r->matched+=(r->blend[i].flip&SATURN_GEOMETRY_FLOAT)!=0;
            if(audit && s->frames==6500) {
                char path[1024];FILE *f;snprintf(path,sizeof path,"%s-after.ops",audit);
                if((f=fopen(path,"wb"))){fwrite(r->blend,sizeof(*r->blend),n,f);fclose(f);}
                fprintf(stderr,"[interp-weld] %u repaired vertex histories\n",repaired);
            }
            r->blend_count=n;
        }
        if(n)memcpy(r->history,cur,n*sizeof(*cur));
        memcpy(r->history_vram,material,VDP1_VRAM_SZ);
    }
    /* Preserve the pair across repeated display fields (e.g. a 30 Hz game).
     * Target buffer numbers alternate independently of primitive identity. */
    for(unsigned i=0;i<r->blend_count;i++) {
        if(!geometry_eligible(&cur[i]))r->blend[i]=r->history[i]=cur[i];
        r->blend[i].target=b;
    }
    r->geometry_age=(unsigned)(s->frames-r->geometry_stamp);
    r->history_count=n;r->history_valid=safe;r->history_width=w;r->history_height=h;
    if(s->frames%300==0)fprintf(stderr,"[interp] field %llu geometry %u matched %u safe %d span %u age %u\n",(unsigned long long)s->frames,n,r->matched,safe,r->geometry_span,r->geometry_age);
    if(s->frames%300==0 && n)fprintf(stderr,"[interp-clear] %u %d %d %d %d\n",cur[0].kind,cur[0].xy[0],cur[0].xy[1],cur[0].xy[2],cur[0].xy[3]);
    return 1;
}
int saturn_vk_interpolation_render(saturn_vk_renderer *r,saturn *s,float alpha,int w,int h,char *error,size_t size) {
    alpha=r->interpolate?(r->geometry_age+alpha)/(float)(r->geometry_span?r->geometry_span:1):1.f;
    if(alpha<0)alpha=0;if(alpha>1)alpha=1;
    r->picture_alpha=alpha;
    r->replaying=1;r->picture_count=0;
    if(alpha<1 && r->matched)for(unsigned i=0;i<r->blend_count;i++) {
        saturn_vk_vdp1_op o=r->blend[i];
        if(o.flip&SATURN_GEOMETRY_FLOAT)for(unsigned k=0;k<8;k++) {
            float old=geometry_xy(&o,k),v=old+((float)r->history[i].xy[k]-old)*alpha;
            memcpy(&o.xy[k],&v,4);
        }
        r->picture_ops[r->picture_count++]=o;
    }
    int ok=saturn_vk_render(r,s,w,h,error,size);r->replaying=0;
    if(!ok)return 0;
    return 1;
}

/* Diagnostic replay into an isolated renderer; never execute the guest walker. */
int saturn_vk_replay_geometry(saturn_vk_renderer *r,saturn *s,
    const saturn_vk_vdp1_op *ops,unsigned count,int w,int h,char *error,size_t error_size) {
    if(!r || count>8192 || r->pending_count)return 0;
    for(unsigned i=0;i<count;i++)if(!queue_vdp1(r,&ops[i]))return 0;
    return saturn_vk_render(r,s,w,h,error,error_size);
}
const char *saturn_vk_device_name(const saturn_vk_renderer *r){return r?r->device_name:"";}
int saturn_vk_is_integrated(const saturn_vk_renderer *r){return r && r->device_type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;}
int saturn_vk_uses_dxgi(const saturn_vk_renderer *r){
#ifdef _WIN32
    return r && r->use_dxgi;
#else
    (void)r; return 0;
#endif
}

saturn_vk_renderer *saturn_vk_create(SDL_Window *window, saturn *s,
                                     char *error, size_t error_size)
{
    return saturn_vk_create_with_gpu(window, s, 0, error, error_size);
}

static int readback_image(saturn_vk_renderer *r,VkImage source, uint32_t *pixels, int width, int height,
                       char *error, size_t error_size)
{
    vkbuf readback = {0};
    if (!r || !source || !pixels || width < 1 || width > 4096 || height < 1 || height > 2160) return 0;
    if (!saturn_vk_present(r,error,error_size)) return 0;
    VK_CHECK(vkWaitForFences(r->device,1,&r->fence,VK_TRUE,UINT64_MAX));
    if (!make_buffer(r,&readback,(VkDeviceSize)width*height*4,error,error_size)) return 0;
    VK_CHECK(vkResetCommandBuffer(r->command,0));
    VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(r->command,&bi));
    image_barrier(r->command,source,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy={0};
    copy.imageSubresource.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;copy.imageSubresource.layerCount=1;
    copy.imageExtent.width=width;copy.imageExtent.height=height;copy.imageExtent.depth=1;
    vkCmdCopyImageToBuffer(r->command,source,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.buffer,1,&copy);
    image_barrier(r->command,source,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,
        VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    VK_CHECK(vkEndCommandBuffer(r->command));
    VK_CHECK(vkResetFences(r->device,1,&r->fence));
    VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=1;si.pCommandBuffers=&r->command;
    VK_CHECK(vkQueueSubmit(r->queue,1,&si,r->fence));
    VK_CHECK(vkWaitForFences(r->device,1,&r->fence,VK_TRUE,UINT64_MAX));
    for (int i=0;i<width*height;i++) {
        const uint8_t *p=(const uint8_t *)readback.map+4*i;
        pixels[i]=0xFF000000u|((uint32_t)p[0]<<16)|((uint32_t)p[1]<<8)|p[2];
    }
    free_buffer(r,&readback);
    return 1;
fail:
    vkDeviceWaitIdle(r->device);
    free_buffer(r,&readback);
    return 0;
}

int saturn_vk_readback(saturn_vk_renderer *r,uint32_t *pixels,int width,int height,char *error,size_t size) {
    if(!r||width>704||height>512)return 0;
    return readback_image(r,r->output,pixels,width,height,error,size);
}
int saturn_vk_readback_presented(saturn_vk_renderer *r,uint32_t *pixels,int width,int height,char *error,size_t size) {
    if(!r||width!=r->presented_width||height!=r->presented_height){set_error(error,size,"Presented image dimensions do not match");return 0;}
    return readback_image(r,r->presented_output,pixels,width,height,error,size);
}
int saturn_vk_readback_display(saturn_vk_renderer *r,uint32_t *pixels,int *width,int *height,int max_width,int max_height,char *error,size_t size) {
    if(!r||!pixels||!width||!height)return 0;
    VkImage src=display_post_active(r)&&r->present_output?r->present_output:r->presented_output;
    int w=display_post_active(r)&&r->present_output?r->present_width:r->presented_width;
    int h=display_post_active(r)&&r->present_output?r->present_height:r->presented_height;
    if(!src||w<1||h<1||w>max_width||h>max_height){set_error(error,size,"Display image out of readback bounds (%dx%d)",w,h);return 0;}
    *width=w;*height=h;
    return readback_image(r,src,pixels,w,h,error,size);
}

int saturn_vk_sync_to_cpu(saturn_vk_renderer *r, saturn *s, char *error, size_t error_size)
{
    if (!r || !r->device || !s) return 0;
    if (r->present_pending && !saturn_vk_present(r, error, error_size)) return 0;
    VK_CHECK(vkWaitForFences(r->device, 1, &r->fence, VK_TRUE, UINT64_MAX));
    const uint32_t *gf = (const uint32_t *)r->fb.map;
    const uint32_t *gm = (const uint32_t *)r->mesh.map;
    for (uint32_t b = 0; b < 2; b++) {
        for (uint32_t i = 0; i < FB_PIXELS; i++) {
            uint32_t fv = gf[b * FB_PIXELS + i];
            uint32_t mv = gm[b * FB_PIXELS + i];
            uint32_t o = i * 2u;
            s->vdp1_fb[b][o]     = (uint8_t)((fv >> 8) & 0xFFu);
            s->vdp1_fb[b][o + 1] = (uint8_t)(fv & 0xFFu);
            s->vdp1_meshfb[b][o]     = (uint8_t)((mv >> 8) & 0xFFu);
            s->vdp1_meshfb[b][o + 1] = (uint8_t)(mv & 0xFFu);
        }
    }
    return 1;
fail:
    return 0;
}

int saturn_vk_sync_from_cpu(saturn_vk_renderer *r, const saturn *s, char *error, size_t error_size)
{
    if (!r || !r->device || !s) return 0;
    if (r->present_pending && !saturn_vk_present(r, error, error_size)) return 0;
    VK_CHECK(vkWaitForFences(r->device, 1, &r->fence, VK_TRUE, UINT64_MAX));
    r->pending_count = 0;
    upload_cpu_framebuffers(r, s);
    r->history_valid = 0;
    r->history_count = 0;
    r->blend_count = 0;
    r->matched = 0;
    r->picture_count = 0;
    r->picture_vram_pending = 0;
    r->rotation_valid = 0;
    r->rotation_pair = 0;
    r->rotation_upload_pending = 0;
    r->geometry_count[0] = r->geometry_count[1] = 0;
    r->geometry_material_valid[0] = r->geometry_material_valid[1] = 0;
    r->quality_ready = 0;
    r->resolved_ready = 0;
    return 1;
fail:
    return 0;
}

void saturn_vk_destroy(saturn_vk_renderer *r)
{
    if(!r)return;if(r->system)vdp1_gpu_bind(r->system,NULL);if(r->device)vkDeviceWaitIdle(r->device);
    game_overlay_vk_destroy(r->overlay);r->overlay=NULL;
    free_buffer(r,&r->quality_fb);free_buffer(r,&r->quality_mesh);
    quality_free_image(r,r->quality_output,r->quality_view,r->quality_memory);
    quality_free_image(r,r->quality_resolved,r->resolved_view,r->resolved_memory);
    quality_free_image(r,r->present_output,r->present_view,r->present_memory);
    if(r->post_pipeline)vkDestroyPipeline(r->device,r->post_pipeline,NULL);
    if(r->post_layout)vkDestroyPipelineLayout(r->device,r->post_layout,NULL);
    if(r->post_desc_pool)vkDestroyDescriptorPool(r->device,r->post_desc_pool,NULL);
    if(r->post_desc_layout)vkDestroyDescriptorSetLayout(r->device,r->post_desc_layout,NULL);
    if(r->vdp1_pipeline)vkDestroyPipeline(r->device,r->vdp1_pipeline,NULL);if(r->vdp2_pipeline)vkDestroyPipeline(r->device,r->vdp2_pipeline,NULL);
    if(r->pipeline_layout)vkDestroyPipelineLayout(r->device,r->pipeline_layout,NULL);if(r->desc_pool)vkDestroyDescriptorPool(r->device,r->desc_pool,NULL);if(r->desc_layout)vkDestroyDescriptorSetLayout(r->device,r->desc_layout,NULL);
    if(r->output_view)vkDestroyImageView(r->device,r->output_view,NULL);if(r->output)vkDestroyImage(r->device,r->output,NULL);if(r->output_memory)vkFreeMemory(r->device,r->output_memory,NULL);
    free_interpolation_resources(r);
    free_buffer(r,&r->tile_refs);free_buffer(r,&r->tile_headers);free_buffer(r,&r->mesh);free_buffer(r,&r->fb);free_buffer(r,&r->ops);free_buffer(r,&r->params);free_buffer(r,&r->cram);free_buffer(r,&r->v2ram);free_buffer(r,&r->v1ram);
    if(r->fence)vkDestroyFence(r->device,r->fence,NULL);if(r->acquired)vkDestroySemaphore(r->device,r->acquired,NULL);if(r->command_pool)vkDestroyCommandPool(r->device,r->command_pool,NULL);
#ifdef _WIN32
    if(r->use_dxgi||r->dxgi_dll||r->d3d11_dll)dxgi_shutdown(r);
#endif
    if(r->device){destroy_swapchain(r);vkDestroyDevice(r->device,NULL);}if(r->surface)vkDestroySurfaceKHR(r->instance,r->surface,NULL);if(r->instance)vkDestroyInstance(r->instance,NULL);
    free(r->geometry_vram[0]);free(r->geometry_vram[1]);
    free(r->geometry[0]);free(r->geometry[1]);free(r->pending);free(r);
}
