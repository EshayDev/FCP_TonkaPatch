#include "rt_casters.hpp"
#include "log.h"
#include <d3dcompiler.h>
#include <memory>
#include <mutex>
#include <utility>

namespace rt_casters {
namespace {
    constexpr char source[] = R"hlsl(
    RWTexture2D<float4> outputMap : register(u0);
    #ifdef CAPTURE
    Texture2DArray<float> cascades : register(t0);
    Texture2D<float4> previousAnchor : register(t1);
    SamplerComparisonState comparison : register(s0);
    cbuffer Viewport : register(b0) {
        float4 camera : packoffset(c42);
        float4 shadowParams : packoffset(c55);
    };
    cbuffer Lighting : register(b1) { float4 rows[6] : packoffset(c8); };

    float4 unproject(int2 cell) {
        float3 a = rows[0].xyz, b = rows[1].xyz, c = rows[2].xyz;
        float3 u = cross(b,c), v = cross(c,a), w = cross(a,b);
        float det = dot(a,u);
        if (!(abs(det)>1e-14 && shadowParams.z>=1)) {
            if (all(cell==0)) outputMap[uint2(0,256)]=previousAnchor.Load(int3(0,0,0));
            return 0;
        }
        u /= det; v /= det; w /= det;
        float4 eye = float4(camera.xyz,1);
        float3 center = float3(dot(eye,rows[0]),dot(eye,rows[1]),dot(eye,rows[2]));
        uint width,height,layers;
        cascades.GetDimensions(width,height,layers);
        float2 size = float2(width,height);
        float2 metres = float2(length(u),length(v))/size;
        // Aim for 24 m across. A cascade can scroll by a single native
        // texel, not necessarily a whole proxy cell. Keep the lattice phase
        // tied to a nearby world point, not to the shadow texture's edge.
        // A local anchor also bounds drift as the sun rotates far from (0,0,0).
        float2 stride = max(1,round((24.0/256)/metres));
        // Reserve two far corner entries for the exact half-axes. A basis
        // derived only from sunlight loses the cascade's roll and leaves
        // diamond-shaped holes even across a continuous blocker.
        if (cell.y == 255 && cell.x == 254) return float4(u*(0.5*stride.x/size.x),-1);
        if (cell.y == 255 && cell.x == 255) return float4(v*(0.5*stride.y/size.y),-2);
        // Retain only the lattice origin, never old depth or coverage. A
        // rounded camera anchor alone shifts every cell at 64 m boundaries.
        float4 prior=previousAnchor.Load(int3(0,0,0));
        float3 anchor=prior.w==1 && all(abs(camera.xyz-prior.xyz)<128)
            ? prior.xyz : floor(camera.xyz/64+0.5)*64;
        float3 offset = camera.xyz-anchor;
        float2 fromAnchor = float2(dot(offset,a),dot(offset,b))*size;
        if (all(cell==0)) {
            // Recenter in whole cells to bound drift as the light rotates.
            // Translation parallel to the light does not affect grid phase.
            if (any(abs(offset)>48)) {
                float2 snapped=round(fromAnchor/stride)*stride/size;
                anchor+=u*snapped.x+v*snapped.y+w*dot(offset,c);
            }
            outputMap[uint2(0,256)]=float4(anchor,1);
        }
        float2 start = center.xy*size-fromAnchor
                     + (floor(fromAnchor/stride+0.5)+cell-128)*stride;
        // Keep the same physical cell when the near cascade scrolls past
        // it. Project its footprint into the next map, including its roll.
        float2 offsetUV=(start+0.5*stride)/size-center.xy;
        float3 lateral=u*offsetUV.x+v*offsetUV.y;
        float2 dx=float2(stride.x,0), dy=float2(0,stride.y);
        uint layer=0;
        float depthBase=center.z;
        if (any(start<0) || any(start+stride>size)) {
            if (layers<2 || shadowParams.z<1) return 0;
            float3 s=rows[3].xyz, t=rows[4].xyz;
            float zScale=dot(rows[5].xyz,w);
            if (!(abs(zScale)>1e-6 && dot(s,s)>0 && dot(t,t)>0)) return 0;
            float4 worldCell=float4(camera.xyz+lateral,1);
            float2 mid=float2(dot(worldCell,rows[3]),dot(worldCell,rows[4]))*size;
            dx=float2(dot(s,u),dot(t,u))*(stride.x/size.x)*size;
            dy=float2(dot(s,v),dot(t,v))*(stride.y/size.y)*size;
            float2 extent=0.5*(abs(dx)+abs(dy));
            if (any(mid<extent) || any(mid+extent>size)) return 0;
            start=mid-0.5*(dx+dy);
            depthBase=dot(worldCell,rows[5]);
            w/=zScale;
            layer=1;
        }
        // A single depth sample turned a wind-blown leaf into a solid 9 cm
        // square or nothing. Estimate coverage of the front layer instead.
        float depths[16];
        float lo=1, hi=0;
        [unroll] for (int i=0;i<16;++i) {
            int2 q = int2(start+((i%4+0.5)*dx+(i/4+0.5)*dy)*0.25);
            float z = cascades.Load(int4(q,layer,0));
            depths[i]=z;
            if (z>0 && z<1) { lo=min(lo,z); hi=max(hi,z); }
        }
        if (hi<lo) return 0;
        float refZ = depths[0]<0.5 ? 0.75 : 0.25;
        float2 probe = floor(start+(dx+dy)*0.125)+0.5;
        bool lit = cascades.SampleCmpLevelZero(comparison,float3(probe/size,layer),refZ)>0.5;
        float front = lit == (depths[0]>refZ) ? lo : hi;
        // On a grazing surface the back of a single cell can be well
        // behind its front. Keep a continuous slope, but never bridge a
        // sudden jump from a foreground cutout to the ground behind it.
        float stepZ = 0;
        [unroll] for (int j=0;j<16;++j) {
            if (j%4) stepZ=max(stepZ,abs(depths[j]-depths[max(0,j-1)]));
            if (j>=4) stepZ=max(stepZ,abs(depths[j]-depths[max(0,j-4)]));
        }
        bool slope = stepZ*length(w)<0.15 && (hi-lo)*length(w)<0.75;
        float weight=0, sum=0;
        uint coverage=0;
        [unroll] for (int k=0;k<16;++k) {
            float z = depths[k];
            float a = z>0 && z<1 ? (slope ? 1 : 1-smoothstep(0.20,0.60,abs(z-front)*length(w))) : 0;
            sum+=z*a;
            weight+=a;
            if (a>=0.5) coverage |= 1u<<k;
        }
        float3 relative = lateral + w*(sum/max(1,weight)-depthBase);
        // Reserve one extra code for solid, steep cells. Flat cells next
        // to holes must keep their original footprint.
        bool steep = coverage==65535 && slope && (hi-lo)*length(w)>.1;
        return float4(camera.xyz+relative,steep ? 65537 : 1+coverage);
    }
    [numthreads(8,8,1)]
    void main(uint3 id : SV_DispatchThreadID) {
        outputMap[id.xy] = unproject(id.xy);
    }
    #else
    Texture2D<float4> world : register(t0);
    cbuffer Snapshot : register(b0) { float4 origin; };
    [numthreads(8,8,1)]
    void main(uint3 id : SV_DispatchThreadID) {
        float4 samplePoint = world.Load(int3(id.xy,0));
        // FP16 sharing is supported on devices that reject shared FP32 RGBA.
        // Each byte is exactly representable, unlike a full 16-bit mask.
        uint bits = uint(clamp(samplePoint.w-1,0,65535));
        float3 p = samplePoint.xyz-origin.xyz;
        // Preserve the two lateral components of the FP16 rounding error
        // in the unused channels beside the cutout mask. Along the light
        // axis this error only changes the hit distance, not the silhouette.
        float2 residual = 0;
        if (samplePoint.w>0 && all(abs(p)<65504)) {
            float3 u = world.Load(int3(254,255,0)).xyz;
            float3 v = world.Load(int3(255,255,0)).xyz;
            float3 delta = p-f16tof32(f32tof16(p));
            residual = float2(dot(delta,u),dot(delta,v))/max(float2(dot(u,u),dot(v,v)),1e-12);
            p = f16tof32(f32tof16(p));
        }
        outputMap[id.xy+uint2(0,256)] = float4(bits&255,bits>>8,residual);
        if (samplePoint.w<0) {
            outputMap[id.xy] = samplePoint;
            return;
        }
        float kind = samplePoint.w==65537 ? 4 : (bits==65535 ? 3 : 2);
        outputMap[id.xy] = samplePoint.w>0 && all(abs(p)<65504) ? float4(p,kind) : 0;
    }
    #endif
    )hlsl";

    struct Resources {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11ComputeShader> captureCS, emitCS;
        ComPtr<ID3D11UnorderedAccessView> output;
        ComPtr<ID3D11ShaderResourceView> input;
        ComPtr<ID3D11Texture2D> texture, anchor;
        ComPtr<ID3D11ShaderResourceView> anchorView;

        HRESULT compile(bool capturePass, ID3D11ComputeShader** shader) {
            const D3D_SHADER_MACRO defines[] = {{"CAPTURE","1"}, {nullptr,nullptr}};
            ComPtr<ID3DBlob> code, errors;
            HRESULT hr = D3DCompile(source,sizeof(source)-1,"RT casters",capturePass ? defines : nullptr,
                                    nullptr,"main","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors);
            if (FAILED(hr)) {
                if (errors) log_line("DXR casters: %s",static_cast<const char*>(errors->GetBufferPointer()));
                return hr;
            }
            return device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,shader);
        }

        HRESULT initialize() {
            // Keep absolute positions in FP32 until the gather's snapshot is known.
            CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R32G32B32A32_FLOAT,256,257,1,1,
                                       D3D11_BIND_UNORDERED_ACCESS|D3D11_BIND_SHADER_RESOURCE);
            HRESULT hr;
            if (FAILED(hr = compile(true,&captureCS)) || FAILED(hr = compile(false,&emitCS)) ||
                FAILED(hr = device->CreateTexture2D(&desc,nullptr,&texture)) ||
                FAILED(hr = device->CreateUnorderedAccessView(texture.Get(),nullptr,&output))) return hr;
            desc.Width = desc.Height = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const float zero[4]{};
            const D3D11_SUBRESOURCE_DATA init{zero,sizeof(zero),0};
            if (FAILED(hr=device->CreateTexture2D(&desc,&init,&anchor)) ||
                FAILED(hr=device->CreateShaderResourceView(anchor.Get(),nullptr,&anchorView))) return hr;
            return device->CreateShaderResourceView(texture.Get(),nullptr,&input);
        }
    };

    struct Cache {
        std::mutex mutex;
        std::shared_ptr<Resources> ready;
        // Render-thread only. Keep this particular allocation alive through emit.
        std::shared_ptr<Resources> pending;
        ComPtr<ID3D11DeviceContext1> context;
        ULONGLONG timestamp{};
    };
    Cache& cache() { static auto* c = new Cache; return *c; }

    void dispatch(ID3D11DeviceContext1* ctx, ID3D11ComputeShader* shader, ID3D11ShaderResourceView* input,
                  ID3D11UnorderedAccessView* output, UINT count, ID3D11Buffer** buffers,
                  const UINT* first = nullptr, const UINT* length = nullptr) {
        ComPtr<ID3D11ComputeShader> oldShader;
        ID3D11ClassInstance* classes[D3D11_SHADER_MAX_INTERFACES]{};
        UINT instances = D3D11_SHADER_MAX_INTERFACES;
        ComPtr<ID3D11ShaderResourceView> oldInput;
        ComPtr<ID3D11UnorderedAccessView> oldOutput;
        ID3D11Buffer* oldBuffers[2]{};
        UINT offsets[2]{}, sizes[2]{};
        ctx->CSGetShader(&oldShader,classes,&instances);
        ctx->CSGetShaderResources(0,1,&oldInput);
        ctx->CSGetUnorderedAccessViews(0,1,&oldOutput);
        ctx->CSGetConstantBuffers1(0,count,oldBuffers,offsets,sizes);

        ctx->CSSetShader(shader,nullptr,0);
        ctx->CSSetConstantBuffers1(0,count,buffers,first,length);
        ctx->CSSetShaderResources(0,1,&input);
        ctx->CSSetUnorderedAccessViews(0,1,&output,nullptr);
        ctx->Dispatch(32,32,1);

        ctx->CSSetUnorderedAccessViews(0,1,oldOutput.GetAddressOf(),nullptr);
        ctx->CSSetShaderResources(0,1,oldInput.GetAddressOf());
        ctx->CSSetConstantBuffers1(0,count,oldBuffers,offsets,sizes);
        ctx->CSSetShader(oldShader.Get(),classes,instances);
        for (UINT i=0; i<instances; ++i) classes[i]->Release();
        for (UINT i=0; i<count; ++i) if (oldBuffers[i]) oldBuffers[i]->Release();
    }
}

void prewarm(ID3D11Device* device) {
    if (!device) return;
    auto& c = cache();
    {
        std::lock_guard lock(c.mutex);
        if (c.ready && c.ready->device.Get()==device) return;
    }
    auto resources = std::make_shared<Resources>();
    resources->device = device;
    HRESULT hr = resources->initialize();
    if (FAILED(hr)) {
        log_line("DXR casters: initialization failed (0x%08lX)",hr);
        return;
    }
    std::lock_guard lock(c.mutex);
    c.ready = std::move(resources);
}

void capture(ID3D11DeviceContext* ctx) {
    auto& c = cache();
    c.pending.reset();
    if (!ctx || ctx->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    std::shared_ptr<Resources> r;
    {
        std::lock_guard lock(c.mutex);
        r = c.ready;
    }
    if (!r) return;
    ComPtr<ID3D11Device> device;
    ctx->GetDevice(&device);
    if (device!=r->device) return;
    if (c.context.Get()!=ctx && FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c.context)))) return;
    ComPtr<ID3D11ShaderResourceView> map;
    ctx->PSGetShaderResources(1,1,&map);
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    if (map) map->GetDesc(&desc);
    if (desc.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
        static bool warned{};
        if (!warned) log_line("DXR casters: expected sun array at PS t1, got %u",unsigned(desc.ViewDimension));
        warned = true;
        return;
    }
    ID3D11Buffer* cb[2]{};
    UINT first[2]{}, length[2]{};
    c.context->PSGetConstantBuffers1(0,2,cb,first,length);
    if (cb[0] && cb[1] && length[0]>=56 && length[1]>=14) {
        ComPtr<ID3D11SamplerState> prior, comparison;
        ctx->PSGetSamplers(1,1,&comparison);
        ctx->CSGetSamplers(0,1,&prior);
        ComPtr<ID3D11ShaderResourceView> oldAnchor;
        ctx->CSGetShaderResources(1,1,&oldAnchor);
        ctx->CSSetShaderResources(1,1,r->anchorView.GetAddressOf());
        ctx->CSSetSamplers(0,1,comparison.GetAddressOf());
        dispatch(c.context.Get(),r->captureCS.Get(),map.Get(),r->output.Get(),2,cb,first,length);
        ctx->CSSetShaderResources(1,1,oldAnchor.GetAddressOf());
        const D3D11_BOX cell{0,256,0,1,257,1};
        ctx->CopySubresourceRegion(r->anchor.Get(),0,0,0,0,r->texture.Get(),0,&cell);
        ctx->CSSetSamplers(0,1,prior.GetAddressOf());
        c.timestamp = GetTickCount64();
        c.pending = std::move(r);
    } else {
        static bool warned{};
        if (!warned) log_line("DXR casters: missing or short sun buffers b0=%u b1=%u",length[0],length[1]);
        warned = true;
    }
    for (auto* buffer : cb) if (buffer) buffer->Release();
}

bool emit(ID3D11DeviceContext* ctx, ID3D11UnorderedAccessView* target, ID3D11Buffer* origin) {
    auto& c = cache();
    auto r = std::move(c.pending);
    if (!r || ctx!=c.context.Get() || !target || !origin || GetTickCount64()-c.timestamp>250) return false;
    dispatch(c.context.Get(),r->emitCS.Get(),r->input.Get(),target,1,&origin);
    return true;
}
}
