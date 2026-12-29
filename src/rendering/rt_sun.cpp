#include "rt_sun.hpp"
#include "log.h"
#include <d3dcompiler.h>
#include <cmath>
#include <mutex>

namespace rt_sun {
namespace {
    // Only used at the two verified sunlight dispatches. Each reads t5.x
    // by integer pixel coordinate; the other channels are not consumed.
    constexpr char resolve[] = R"(
    Texture2D<float4> rays : register(t4);
    Texture2D<float4> shadow : register(t5);
    Texture2D<float4> frame : register(t8);
    Texture2D<float> depth : register(t11);
    RWTexture2D<float> mask : register(u0);
    cbuffer Tile : register(b2) {
        float4 invX : packoffset(c0);
        float4 invY : packoffset(c1);
        float4 invZ : packoffset(c2);
        float4 invW : packoffset(c3);
        float4 extent : packoffset(c5);
    };
    cbuffer Light : register(b3) {
        float4 sunColor : packoffset(c3);
        float4 sunDirection : packoffset(c4);
    };
    // Both tiled variants pack a tangent frame in GBufferT1. Compare the
    // decoded normal, not the quaternion (tangent seams and omitted component).
    float3 normalAt(int2 p) {
        float4 f = frame.Load(int3(p,0));
        float3 v = (f.xyz - 0.5) * 1.41421356;
        float m = sqrt(saturate(1-dot(v,v)));
        uint k = uint(f.w*3);
        float4 q = float4(k==1 ? m : v.y, k==2 ? m : v.z,
                          k==3 ? m : (k==1 ? v.y : (k==2 ? v.z : v.x)), k==0 ? m : v.x);
        return float3(2*(q.w*q.y-q.x*q.z), 2*(q.w*q.z+q.x*q.y), 1-2*(q.w*q.w+q.x*q.x));
    }
    // Reciprocal view depth is affine on a plane. Choose the gentler
    // one-sided derivative to avoid projecting across a silhouette.
    float slope(int2 p, int2 step, float c) {
        float a = depth.Load(int3(p-step,0));
        float b = depth.Load(int3(p+step,0));
        return (abs(c-a)<abs(b-c) ? c-a : b-c)*invW.z +
               dot(step*extent.zw*float2(2,-2),invW.xy);
    }
    // Two half-resolution texels of overlap for the shadow edge search.
    groupshared float4 samples[64];
    groupshared float3 normals[64];
    groupshared float displaced[64];
    [numthreads(8,8,1)]
    void main(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
        int2 p = id.xy;
        int2 q = int2((id.xy-local.xy)/2)+int2(index%8,index/8)-2;
        float4 ray = rays.Load(int3(q,0));
        samples[index] = ray;
        normals[index] = normalAt(2*q);
        float raster = shadow.Load(int3(2*q,0)).x;
        displaced[index] = ray.y > 0 ? smoothstep(.35,.85,raster)*smoothstep(.12,.55,raster-ray.x) : 0;
        GroupMemoryBarrierWithGroupSync();
        if (any(p >= int2(extent.xy))) return;
        float native = shadow.Load(int3(p,0)).x;
        float raw = depth.Load(int3(p,0));
        float2 ndc = (p+0.5)*extent.zw*float2(2,-2)+float2(-1,1);
        float w = dot(invW, float4(ndc,raw,1));
        float result = native;
        if (raw > 0 && raw < 1 && w > 1.0/24 && any(sunColor.rgb > 0)) {
            int base = 18+(local.y/2)*8+local.x/2;
            float3 n = normalAt(p);
            float2 gradient = float2(slope(p,int2(1,0),raw),slope(p,int2(0,1),raw));
            float sum=0, weight=0;
            float2 oct=0;
            // Receivers sit on even pixels. A quadratic B-spline gives
            // [1/8, 3/4, 1/8] there and [1/2, 1/2] between them.
            [unroll] for (int j=-1;j<=1;++j)
            [unroll] for (int i=-1;i<=1;++i) {
                int tap = base+8*j+i;
                int2 d = 2*int2(i,j)-(p&1);
                float2 kernel = 0.125*max(0,6-2*abs(d)-max(0,abs(d)-1));
                float4 s = samples[tap];
                float error = abs(s.y*(w+dot(gradient,d))-1);
                float match = 1-smoothstep(0.0015,0.006,error);
                match *= 1-smoothstep(0.012,0.035,abs(s.y*w-1));
                match *= smoothstep(0.65,0.94,dot(n,normals[tap]));
                float a = kernel.x*kernel.y*match;
                sum += a*s.x;
                weight += a;
                oct += a*s.zw;
            }
            if (weight>0.08) {
                // All valid taps share one direction. An invalid base tap
                // shouldn't discard the other receivers in its 2x2 block.
                oct /= weight;
                float3 axis = float3(oct, 1-abs(oct.x)-abs(oct.y));
                axis.xy -= float2(axis.x>=0?1:-1,axis.y>=0?1:-1)*saturate(-axis.z);
                float light = smoothstep(0.99998,0.999995,dot(normalize(axis),-normalize(sunDirection.xyz)));
                // Measure radial range, not just view depth: turning in place
                // must not move the transition across a stationary receiver.
                float range = rcp(w);
                if (abs(invW.z) > 1e-6) {
                    float3 eye = float3(invX.z,invY.z,invZ.z)/invW.z;
                    float3 x = float3(invX.x,invY.x,invZ.x) - eye*invW.x;
                    float3 y = float3(invX.y,invY.y,invZ.y) - eye*invW.y;
                    float3 z = float3(invX.w,invY.w,invZ.w) - eye*invW.w;
                    range = length(x*ndc.x + y*ndc.y + z)/w;
                }
                float blend = (1-smoothstep(14,24,range))*light*smoothstep(0.08,0.25,weight);
                float traced = saturate(sum/weight);
                // A miss in the partial scene cannot clear a canopy or roof.
                // Only move a raster edge if rays found displaced shadow
                // on a nearby, coplanar, otherwise sunlit receiver.
                [branch] if (traced > native && blend > 0) {
                    float support = 0;
                    // Test the cheap coverage bound first. Most tiles have
                    // no displaced shadow, so avoid 25 plane/normal tests.
                    float bound = 0;
                    [unroll] for (int y=-2;y<=2;++y)
                    [unroll] for (int x=-2;x<=2;++x)
                        bound = max(bound, displaced[base+8*y+x]);
                    [branch] if (bound > 0) {
                        [unroll] for (int v=-2;v<=2;++v)
                        [unroll] for (int u=-2;u<=2;++u) {
                            int tap = base+8*v+u;
                            float2 d = 2*int2(u,v)-(p&1);
                            float z = samples[tap].y;
                            float plane = abs(z*(w+dot(gradient,d))-1);
                            float match = (1-smoothstep(.002,.008,plane)) *
                                          (1-smoothstep(.02,.05,abs(z*w-1))) *
                                          smoothstep(.70,.95,dot(n,normals[tap]));
                            support = max(support, displaced[tap]*match*(1-smoothstep(9,25,dot(d,d))));
                        }
                    }
                    blend *= support;
                }
                result = lerp(native,traced,blend);
            }
        }
        mask[p] = result;
    })";

    // The worker only publishes a finished device object. All immediate
    // context state and staging resources remain render-thread owned.
    struct Prepared {
        std::mutex mutex;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11ComputeShader> shader;
    };
    Prepared& prepared() { static auto* p = new Prepared; return *p; }

    struct State {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext1> context;
        ComPtr<ID3D11Buffer> direction;
        ComPtr<ID3D11ComputeShader> shader;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        ComPtr<ID3D11UnorderedAccessView> output;
        UINT width{},height{},age{};
        bool pending{},ready{},traced{};
        float x{},y{},z{};

        bool initialize(ID3D11DeviceContext* ctx) {
            if (context.Get()!=ctx) {
                *this = {};
                if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&context)))) return false;
                ctx->GetDevice(&device);
            }
            if (shader) return ready;
            auto& cache=prepared();
            {
                std::lock_guard lock(cache.mutex);
                if (cache.device!=device || !cache.shader) return false;
                shader=cache.shader;
            }
            CD3D11_BUFFER_DESC desc(16,0,D3D11_USAGE_STAGING,D3D11_CPU_ACCESS_READ);
            if (FAILED(device->CreateBuffer(&desc,nullptr,&direction))) {
                log_line("DXR sun: initialization failed, keeping original shadow mask");
                return false;
            }
            ready = true;
            return true;
        }
        bool resize(UINT w, UINT h) {
            if (width==w && height==h) return output != nullptr;
            width=w; height=h;
            output.Reset(); texture.Reset(); view.Reset();
            CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R32_FLOAT,w,h,1,1,
                                       D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS);
            if (FAILED(device->CreateTexture2D(&desc,nullptr,&texture)) ||
                FAILED(device->CreateShaderResourceView(texture.Get(),nullptr,&view)) ||
                FAILED(device->CreateUnorderedAccessView(texture.Get(),nullptr,&output))) return false;
            return true;
        }
    };
    State& state() { static auto* s = new State; return *s; }
}

void prewarm(ID3D11Device* device) {
    if (!device) return;
    auto& cache=prepared();
    {
        std::lock_guard lock(cache.mutex);
        if (cache.device.Get()==device) return;
    }
    ComPtr<ID3DBlob> code,errors;
    ComPtr<ID3D11ComputeShader> shader;
    if (FAILED(D3DCompile(resolve,sizeof(resolve)-1,"Sun resolve",nullptr,nullptr,"main","cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors)) ||
        FAILED(device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader))) {
        log_line("DXR sun: resolve unavailable, keeping native shadows: %s",
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader creation failed");
        return;
    }
    std::lock_guard lock(cache.mutex);
    cache.device=device;
    cache.shader=shader;
}

void configure(ID3D11DeviceContext* ctx,rt_scene::Parameters& p) {
    auto& s=state();
    s.traced=false;
    if (s.context.Get()!=ctx || !s.ready) return;
    if (s.pending) {
        D3D11_MAPPED_SUBRESOURCE m{};
        auto hr=ctx->Map(s.direction.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&m);
        if (SUCCEEDED(hr)) {
            const float* a=static_cast<const float*>(m.pData);
            float len=std::sqrt(a[0]*a[0]+a[1]*a[1]+a[2]*a[2]);
            if (len>.9f && len<1.1f) {
                s.x=-a[0]/len; s.y=-a[1]/len; s.z=-a[2]/len;
                s.age=0;
            } else {
                if (s.age<100) log_line("DXR sun: invalid light length %.4f, using native mask",len);
                s.age=100;
            }
            ctx->Unmap(s.direction.Get(),0);
            s.pending=false;
        } else if (hr!=DXGI_ERROR_WAS_STILL_DRAWING) s.pending=false;
    }
    if (++s.age>8 || s.x*s.x+s.y*s.y+s.z*s.z<.99f) return;
    p.sunX=s.x; p.sunY=s.y; p.sunZ=s.z; p.sunRadius=.006f;
    s.traced=true;
}

ComPtr<ID3D11ShaderResourceView> bind(ID3D11DeviceContext* ctx,ID3D11ComputeShader* original,
                                     ID3D11ShaderResourceView* rays,UINT gx,UINT gy) {
    auto& s=state();
    if (!rays || !s.initialize(ctx)) return {};
    ComPtr<ID3D11Buffer> light;
    UINT first=0,length=0;
    s.context->CSGetConstantBuffers1(3,1,&light,&first,&length);
    if (!light || length<5) return {};
    D3D11_BUFFER_DESC cb{};
    light->GetDesc(&cb);
    if ((UINT64(first)+5)*16>cb.ByteWidth) return {};
    if (!s.pending) {
        const UINT offset=(first+4)*16;
        const D3D11_BOX box{offset,0,0,offset+16,1,1};
        ctx->CopySubresourceRegion(s.direction.Get(),0,0,0,0,light.Get(),0,&box);
        s.pending=true;
    }
    if (!s.traced) return {};
    ComPtr<ID3D11ShaderResourceView> native,depth,normal,prior;
    ComPtr<ID3D11UnorderedAccessView> out;
    ComPtr<ID3D11Buffer> camera;
    ctx->CSGetShaderResources(5,1,&native);
    ctx->CSGetShaderResources(8,1,&normal);
    ctx->CSGetShaderResources(11,1,&depth);
    ctx->CSGetUnorderedAccessViews(0,1,&out);
    ctx->CSGetConstantBuffers(2,1,&camera);
    D3D11_TEXTURE2D_DESC d{},z{},r{},o{},n{};
    if (!camera || !texture_behind(native.Get(),d) || !texture_behind(depth.Get(),z) ||
        !texture_behind(rays,r) || !texture_behind(out.Get(),o) ||
        !texture_behind(normal.Get(),n) || n.Width!=o.Width || n.Height!=o.Height ||
        d.Width!=o.Width || d.Height!=o.Height || z.Width!=o.Width || z.Height!=o.Height ||
        gx!=(d.Width+7)/8 || gy!=(d.Height+7)/8 || r.Width!=(d.Width+1)/2 || r.Height!=(d.Height+1)/2 ||
        !s.resize(d.Width,d.Height)) {
        static bool reported{};
        if (!reported) log_line("DXR sun: unsupported mask %ux%u depth %ux%u frame %ux%u rays %ux%u target %ux%u",
                                d.Width,d.Height,z.Width,z.Height,n.Width,n.Height,r.Width,r.Height,o.Width,o.Height);
        reported=true;
        return {};
    }
    for (auto* srv : {native.Get(),depth.Get(),normal.Get(),rays}) {
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        srv->GetDesc(&view);
        if (view.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip) return {};
    }
    ctx->CSGetShaderResources(4,1,&prior);
    ctx->CSSetShaderResources(4,1,&rays);
    ctx->CSSetUnorderedAccessViews(0,1,s.output.GetAddressOf(),nullptr);
    ctx->CSSetShader(s.shader.Get(),nullptr,0);
    ctx->Dispatch(gx,gy,1);
    ctx->CSSetShader(original,nullptr,0);
    ctx->CSSetUnorderedAccessViews(0,1,out.GetAddressOf(),nullptr);
    ctx->CSSetShaderResources(4,1,prior.GetAddressOf());
    ctx->CSSetShaderResources(5,1,s.view.GetAddressOf());
    return native;
}
}
