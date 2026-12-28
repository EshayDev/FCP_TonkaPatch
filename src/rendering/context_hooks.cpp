// A DirectX object starts with a table of pointers to its functions (the "vtable"). The
// game calls DirectX through this table, so replacing an entry makes the game call us.
#include "context_hooks.h"
#include "lighting.hpp"
#include "camera.h"
#include "context_state.h"
#include "log.h"
#include "scene_finder.h"
#include "texture_detail.h"
#include "upscaler.h"

#include <string.h>

// Positions in the table, in the order in which DirectX declares the functions.
enum
{
    PS_SET_SAMPLERS = 10,
    MAP = 14,
    UNMAP = 15,
    UPDATE_SUBRESOURCE = 48,
    UPDATE_SUBRESOURCE1 = 116,
    OM_SET_RENDER_TARGETS = 33,
    OM_SET_RENDER_TARGETS_AND_UAVS = 34,
};

typedef void (STDMETHODCALLTYPE* SetSamplersFunction)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);
typedef HRESULT (STDMETHODCALLTYPE* MapFunction)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
typedef void (STDMETHODCALLTYPE* UnmapFunction)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
typedef void (STDMETHODCALLTYPE* SetTargetsFunction)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
typedef void (STDMETHODCALLTYPE* SetTargetsAndUavsFunction)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
                                                            UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);

static SetSamplersFunction original_set_samplers;
static void (STDMETHODCALLTYPE* original_update)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
static void (STDMETHODCALLTYPE* original_update1)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT, UINT);
static MapFunction original_map;
static UnmapFunction original_unmap;
static SetTargetsFunction original_set_targets;
static SetTargetsAndUavsFunction original_set_targets_and_uavs;

static ID3D11DeviceContext* hooked_context;


// ---- Camera buffers ----
//
// To send numbers to the graphics card, the game calls Map, which gives it a piece of
// memory, writes the numbers there, and calls Unmap. For buffers that may contain a camera we
// give the game our own memory instead. At Unmap we can then change the numbers before
// copying them to the real place. (Reading them back from the real memory would be slow.)

struct BorrowedBuffer
{
    ID3D11Resource* buffer = nullptr;  // null = this entry is free
    void* real_memory = nullptr;
    UINT size = 0;
    alignas(16) float numbers[LARGEST_CAMERA_BUFFER / sizeof(float)];
};
static BorrowedBuffer borrowed_buffers[16];

static void note_upload(UINT size, UINT path)
{
    if (size < 896) return;
    static UINT seen[36][2], used;
    if (used == 36) return;
    for (UINT i = 0; i < used; ++i)
        if (seen[i][0] == size && seen[i][1] == path) return;
    seen[used][0] = size;
    seen[used++][1] = path;
    log_line("Primal constants: %u bytes, %s", size, path == 0 ? "UpdateSubresource" :
             path == 1 ? "UpdateSubresource1" : path == D3D11_MAP_WRITE_DISCARD ? "discard" : "no-overwrite");
}

// Returns 0 if it is not a constant buffer.
static UINT constant_buffer_size(ID3D11Resource* resource)
{
    if (!resource) return 0;
    D3D11_RESOURCE_DIMENSION kind;
    resource->GetType(&kind);
    if (kind != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;

    D3D11_BUFFER_DESC description;
    ((ID3D11Buffer*)resource)->GetDesc(&description);
    return (description.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? description.ByteWidth : 0;
}

static HRESULT STDMETHODCALLTYPE our_map(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT part, D3D11_MAP type,
                                         UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped)
{
    const HRESULT result = original_map(context, resource, part, type, flags, mapped);

    const bool game_will_write = SUCCEEDED(result) && mapped &&
        (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE);
    if (context != hooked_context || !game_will_write || mod_is_drawing || !upscaler_is_wanted()) return result;

    const UINT size = constant_buffer_size(resource);
    note_upload(size, type);
    // Never replace a no-overwrite mapping: it may share live data with earlier draws.
    if (type != D3D11_MAP_WRITE_DISCARD || !camera_wants_buffer(size)) return result;

    for (BorrowedBuffer& borrowed : borrowed_buffers)
    {
        if (borrowed.buffer) continue;
        borrowed.buffer = resource;
        borrowed.real_memory = mapped->pData;
        borrowed.size = size;
        // Unwritten padding must not look like a previous frame's viewport.
        memset(borrowed.numbers, 0, size);
        mapped->pData = borrowed.numbers;
        break;
    }
    return result;
}

static void STDMETHODCALLTYPE our_unmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT part)
{
    if (context != hooked_context) return original_unmap(context, resource, part);
    for (BorrowedBuffer& borrowed : borrowed_buffers)
    {
        if (borrowed.buffer != resource) continue;
        camera_edit_buffer(borrowed.numbers, borrowed.size);
        memcpy(borrowed.real_memory, borrowed.numbers, borrowed.size);
        borrowed.buffer = nullptr;
        break;
    }
    original_unmap(context, resource, part);
}


static const void* update_data(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT part,
                               const D3D11_BOX* box, const void* data, UINT path)
{
    alignas(16) static float copy[LARGEST_CAMERA_BUFFER / sizeof(float)];
    if (context == hooked_context && !mod_is_drawing && data && data != copy && !part && upscaler_is_wanted())
    {
        UINT size = constant_buffer_size(resource);
        if (box)
        {
            if (box->right > size || box->left >= box->right || box->left % 256) return data;
            size = box->right - box->left;
        }
        note_upload(size, path);
        if (camera_wants_buffer(size))
        {
            memcpy(copy, data, size);
            camera_edit_buffer(copy, size);
            data = copy;
        }
    }
    return data;
}

static void STDMETHODCALLTYPE our_update(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT part,
                                         const D3D11_BOX* box, const void* data, UINT row, UINT slice)
{
    original_update(context, resource, part, box, update_data(context, resource, part, box, data, 0), row, slice);
}

static void STDMETHODCALLTYPE our_update1(ID3D11DeviceContext1* context, ID3D11Resource* resource, UINT part,
                                          const D3D11_BOX* box, const void* data, UINT row, UINT slice, UINT flags)
{
    original_update1(context, resource, part, box, update_data(context, resource, part, box, data, 1), row, slice, flags);
}

// ---- Drawing targets ----

static void before_targets_change(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth)
{
    if (mod_is_drawing) return;
    static bool after_geometry;
    static unsigned reports;
    if (reports < 4 && after_geometry)
    {
        ComPtr<ID3D11DeviceContext1> extended;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&extended))))
        {
            ComPtr<ID3D11Buffer> buffer;
            UINT first = 0, length = 0;
            extended->VSGetConstantBuffers1(0, 1, &buffer, &first, &length);
            log_line("Primal geometry VS b0: %u bytes, offset %u, bound %u",
                     constant_buffer_size(buffer.Get()), first * 16, length * 16);
        }
        ++reports;
    }
    after_geometry = count >= 5 && count <= 8 && targets && targets[4] && depth;
    if (scene_finder_target_changed(context, count, targets, depth))
        context_hooks_install(context);  // our own drawing can remove the hooks
}

static void STDMETHODCALLTYPE our_set_targets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                                              ID3D11DepthStencilView* depth)
{
    if (context != hooked_context) return original_set_targets(context, count, targets, depth);
    before_targets_change(context, count, targets, depth);
    original_set_targets(context, count, targets, depth);
}

static void STDMETHODCALLTYPE our_set_targets_and_uavs(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                                                       ID3D11DepthStencilView* depth, UINT first_uav, UINT uav_count,
                                                       ID3D11UnorderedAccessView* const* uavs, const UINT* counters)
{
    if (context != hooked_context)
        return original_set_targets_and_uavs(context, count, targets, depth, first_uav, uav_count, uavs, counters);
    before_targets_change(context, count, targets, depth);
    original_set_targets_and_uavs(context, count, targets, depth, first_uav, uav_count, uavs, counters);
}


// ---- Samplers ----

static void STDMETHODCALLTYPE our_set_samplers(ID3D11DeviceContext* context, UINT first, UINT count, ID3D11SamplerState* const* samplers)
{
    ID3D11SamplerState* replaced[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    if (context == hooked_context && samplers && count <= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT && texture_detail_replace(context, count, samplers, replaced))
        samplers = replaced;
    original_set_samplers(context, first, count, samplers);
}


// ---- Installing ----

template <class Function> static void install(void** table, int position, Function our_function, Function& original)
{
    if (table[position] == (void*)our_function) return;
    replace_pointer(&table[position], (void*)our_function, (void**)&original);
}

void context_hooks_install(ID3D11DeviceContext* context)
{
    if (!hooked_context)
    {
        hooked_context = context;
        ComPtr<ID3D11DeviceContext1> extended;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&extended))) && extended.Get() == context)
            install(*(void***)extended.Get(), UPDATE_SUBRESOURCE1, &our_update1, original_update1);
        log_line("watching the game's DirectX 11 context");
    }
    if (context != hooked_context) return;

    fcp::rendering::refresh_lighting_hooks(context);
    void** table = *(void***)context;
    install(table, PS_SET_SAMPLERS, &our_set_samplers, original_set_samplers);
    install(table, UPDATE_SUBRESOURCE, &our_update, original_update);
    install(table, MAP, &our_map, original_map);
    install(table, UNMAP, &our_unmap, original_unmap);
    install(table, OM_SET_RENDER_TARGETS, &our_set_targets, original_set_targets);
    install(table, OM_SET_RENDER_TARGETS_AND_UAVS, &our_set_targets_and_uavs, original_set_targets_and_uavs);
}
