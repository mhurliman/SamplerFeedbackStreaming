//*********************************************************
//
// Copyright 2020 Intel Corporation 
//
// Permission is hereby granted, free of charge, to any 
// person obtaining a copy of this software and associated 
// documentation files(the "Software"), to deal in the Software 
// without restriction, including without limitation the rights 
// to use, copy, modify, merge, publish, distribute, sublicense, 
// and/or sell copies of the Software, and to permit persons to 
// whom the Software is furnished to do so, subject to the 
// following conditions :
// The above copyright notice and this permission notice shall 
// be included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, 
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF 
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT.IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT 
// HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, 
// WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, 
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER 
// DEALINGS IN THE SOFTWARE.
//
//*********************************************************

#include "pch.h"

#include "InternalResources.h"
#include "XeTexture.h"

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
Streaming::InternalResources::InternalResources(
    ID3D12Device8* in_pDevice,
    const XeTexture& m_textureFileInfo,
    // need the swap chain count so we can create per-frame upload buffers
    UINT in_swapChainBufferCount) :
    m_packedMipInfo{}, m_tileShape{}, m_numTilesTotal(0)
{
    // create reserved resource
    {
        D3D12_RESOURCE_DESC rd = CD3DX12_RESOURCE_DESC::Tex2D(
            m_textureFileInfo.GetFormat(),
            m_textureFileInfo.GetImageWidth(),
            m_textureFileInfo.GetImageHeight(), 1,
            (UINT16)m_textureFileInfo.GetMipCount()
        );

        // Layout must be D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE when creating reserved resources
        rd.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;

        ThrowIfFailed(in_pDevice->CreateReservedResource(
            &rd,
            // application is allowed to use before packed mips are loaded, but it's really a copy dest
            D3D12_RESOURCE_STATE_COMMON,
            nullptr,
            IID_PPV_ARGS(&m_tiledResource)));

        NameStreamingTexture();
    }

    // query the reserved resource for its tile properties
    // allocate data structure according to tile properties
    {
        UINT subresourceCount = GetTiledResource()->GetDesc().MipLevels;
        m_tiling.resize(subresourceCount);
        in_pDevice->GetResourceTiling(GetTiledResource(), &m_numTilesTotal, &m_packedMipInfo, &m_tileShape, &subresourceCount, 0, &m_tiling[0]);
    }

    // CPU heap used for ClearUnorderedAccessView on feedback map
    {
        D3D12_DESCRIPTOR_HEAP_DESC desc = {};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = 2; // one per SamplerFeedbackMode: min mip, mip region used
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ThrowIfFailed(in_pDevice->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&m_clearUavHeap)));
        m_clearUavHeap->SetName(L"m_clearUavHeap");
        m_clearUavDescriptorSize = in_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    // create the min mip feedback map (the default)
    m_feedbackResource = CreateFeedbackMap(in_pDevice, DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE,
        CD3DX12_CPU_DESCRIPTOR_HANDLE(m_clearUavHeap->GetCPUDescriptorHandleForHeapStart(), (INT)SamplerFeedbackMode::MinMip, m_clearUavDescriptorSize));
    m_feedbackResource->SetName(L"m_feedbackResource");

    m_numReadbackBuffers = in_swapChainBufferCount;

    // describe mip region used decode target & readback layout. resources are created on first use.
    {
        // decode target mip s must hold the region grid of mip s: at least ceil(width_s / regionWidth) wide.
        // a power-of-two top level guarantees that for every mip: (pow2 >> s) >= ceil(NumTilesWidth / 2^s)
        auto NextPow2 = [](UINT v) { UINT p = 1; while (p < v) { p <<= 1; } return p; };
        const UINT mipCount = m_tiledResource->GetDesc().MipLevels;
        UINT width = NextPow2(GetNumTilesWidth());
        UINT height = NextPow2(GetNumTilesHeight());
        // the decode target must have the paired texture's mip count, which requires max(width, height) >= 2^(mipCount-1)
        while (std::max(width, height) < (1u << (mipCount - 1))) { width <<= 1; }
        m_mipRegionUsedDecodeDesc = MipRegionUsedDecodeDesc{ width, height, mipCount };

        // readback buffer holds the region grid of each standard mip (packed mips are not streamed)
        UINT64 offset = 0;
        m_mipRegionUsedLayout.resize(m_packedMipInfo.NumStandardMips);
        for (UINT s = 0; s < m_packedMipInfo.NumStandardMips; s++)
        {
            const UINT w = m_tiling[s].WidthInTiles;
            const UINT h = m_tiling[s].HeightInTiles;
            ASSERT((w <= std::max(1u, width >> s)) && (h <= std::max(1u, height >> s)));

            auto& layout = m_mipRegionUsedLayout[s];
            layout.Offset = offset;
            layout.Footprint = { DXGI_FORMAT_R8_UINT, w, h, 1,
                (w + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) };

            offset += UINT64(layout.Footprint.RowPitch) * h;
            offset = (offset + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        }
    }

#if RESOLVE_TO_TEXTURE
    // create gpu-side resolve destination
    {
        D3D12_RESOURCE_DESC rd = CD3DX12_RESOURCE_DESC::Buffer(GetNumTilesWidth() * GetNumTilesHeight());
        const auto heapProperties = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);

        const auto textureDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8_UINT, GetNumTilesWidth(), GetNumTilesHeight(), 1, 1);

        ThrowIfFailed(in_pDevice->CreateCommittedResource(
            &heapProperties,
            D3D12_HEAP_FLAG_NONE,
            &textureDesc,
            // NOTE: though used as RESOLVE_DEST, it is also copied to the CPU
            // start in the copy_source state to align with transition barrier logic in TileUpdateManager
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            nullptr,
            IID_PPV_ARGS(&m_resolvedResource)));
        m_resolvedResource->SetName(L"m_resolvedResource");
    }
#endif

    {
        D3D12_RESOURCE_DESC rd = CD3DX12_RESOURCE_DESC::Buffer(GetNumTilesWidth() * GetNumTilesHeight());
        const auto resolvedHeapProperties = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);

#if RESOLVE_TO_TEXTURE
        // CopyTextureRegion requires pitch multiple of D3D12_TEXTURE_DATA_PITCH_ALIGNMENT = 256
        UINT pitch = GetNumTilesWidth();
        pitch = (pitch + 0x0ff) & ~0x0ff;
        rd.Width = pitch * GetNumTilesHeight();
#endif

        m_resolvedReadback.resize(in_swapChainBufferCount);

        for (auto& b : m_resolvedReadback)
        {
            ThrowIfFailed(in_pDevice->CreateCommittedResource(
                &resolvedHeapProperties,
                D3D12_HEAP_FLAG_NONE,
                &rd,
#if RESOLVE_TO_TEXTURE
                // start in the copy_source state to align with transition barrier logic in TileUpdateManager
                D3D12_RESOURCE_STATE_COPY_DEST,
#else
                D3D12_RESOURCE_STATE_RESOLVE_DEST,
#endif
                nullptr,
                IID_PPV_ARGS(&b)));
        }
    }
}

//-----------------------------------------------------------------------------
// create a feedback map paired with the reserved resource, with mip region = tile size
// also create its UAV in the CPU-only clear heap
//-----------------------------------------------------------------------------
Streaming::ComPtr<ID3D12Resource2> Streaming::InternalResources::CreateFeedbackMap(ID3D12Device8* in_pDevice,
    DXGI_FORMAT in_format, D3D12_CPU_DESCRIPTOR_HANDLE in_uavDescriptor)
{
    ComPtr<ID3D12Resource2> feedbackResource;

    // the dimensions of the feedback map must match the size of the streaming texture
    // for MIP_REGION_USED, the feedback map also has the paired texture's mip count; the mip region applies to every mip
    auto desc = m_tiledResource->GetDesc();
    D3D12_RESOURCE_DESC1 sfbDesc = CD3DX12_RESOURCE_DESC1::Tex2D(
        in_format,
        desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels);
    sfbDesc.SamplerFeedbackMipRegion = D3D12_MIP_REGION{
        GetTileTexelWidth(), GetTileTexelHeight(), 1 };

    // the feedback texture must be in the unordered state to be written, then transitioned to RESOLVE_SOURCE
    sfbDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    const auto heapProperties = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    ThrowIfFailed(in_pDevice->CreateCommittedResource2(
        &heapProperties, D3D12_HEAP_FLAG_NONE,
        &sfbDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr, // not a render target, so optimized clear value illegal. That's ok, clear value is ignored on feedback maps
        nullptr, IID_PPV_ARGS(&feedbackResource)));

    // now that both feedback map and paired texture have been created,
    // can create the sampler feedback view
    in_pDevice->CreateSamplerFeedbackUnorderedAccessView(
        m_tiledResource.Get(),
        feedbackResource.Get(),
        in_uavDescriptor);

    return feedbackResource;
}

//-----------------------------------------------------------------------------
// MIP_REGION_USED feedback map and cpu-readable buffers sized for each mip's region grid
//-----------------------------------------------------------------------------
void Streaming::InternalResources::CreateMipRegionUsedResources(ID3D12Device8* in_pDevice)
{
    m_feedbackResourceMipRegionUsed = CreateFeedbackMap(in_pDevice, DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE,
        CD3DX12_CPU_DESCRIPTOR_HANDLE(m_clearUavHeap->GetCPUDescriptorHandleForHeapStart(), (INT)SamplerFeedbackMode::MipRegionUsed, m_clearUavDescriptorSize));
    m_feedbackResourceMipRegionUsed->SetName(L"m_feedbackResourceMipRegionUsed");

    UINT64 bufferSize = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    if (m_mipRegionUsedLayout.size())
    {
        const auto& last = m_mipRegionUsedLayout.back();
        bufferSize = last.Offset + UINT64(last.Footprint.RowPitch) * last.Footprint.Height;
    }

    const auto rd = CD3DX12_RESOURCE_DESC::Buffer(bufferSize);
    const auto heapProperties = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
    m_resolvedReadbackMipRegionUsed.resize(m_numReadbackBuffers);
    for (auto& b : m_resolvedReadbackMipRegionUsed)
    {
        ThrowIfFailed(in_pDevice->CreateCommittedResource(
            &heapProperties, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&b)));
        b->SetName(L"m_resolvedReadbackMipRegionUsed");
    }
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
void Streaming::InternalResources::SetFeedbackMode(ID3D12Device8* in_pDevice, SamplerFeedbackMode in_mode)
{
    if ((SamplerFeedbackMode::MipRegionUsed == in_mode) && (nullptr == m_feedbackResourceMipRegionUsed))
    {
        CreateMipRegionUsedResources(in_pDevice);
    }
    m_feedbackMode = in_mode;
}

ID3D12Resource* Streaming::InternalResources::GetOpaqueFeedback() const
{
    if (SamplerFeedbackMode::MipRegionUsed == m_feedbackMode)
    {
        return m_feedbackResourceMipRegionUsed.Get();
    }
    return m_feedbackResource.Get();
}

D3D12_CPU_DESCRIPTOR_HANDLE Streaming::InternalResources::GetFeedbackUavDescriptor() const
{
    return CD3DX12_CPU_DESCRIPTOR_HANDLE(m_clearUavHeap->GetCPUDescriptorHandleForHeapStart(), (INT)m_feedbackMode, m_clearUavDescriptorSize);
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
void Streaming::InternalResources::ClearFeedback(
    ID3D12GraphicsCommandList* out_pCmdList,
    const D3D12_GPU_DESCRIPTOR_HANDLE in_gpuDescriptor)
{
    // CPU descriptor corresponding to separate CPU heap /not/ bound to command list
    D3D12_CPU_DESCRIPTOR_HANDLE secondHeapCPU = GetFeedbackUavDescriptor();

    // note clear value is ignored when clearing feedback maps
    UINT clearValue[4]{};
    out_pCmdList->ClearUnorderedAccessViewUint(
        in_gpuDescriptor,
        secondHeapCPU,
        GetOpaqueFeedback(),
        clearValue, 0, nullptr);
}

//-----------------------------------------------------------------------------
// decode every mip of the MIP_REGION_USED feedback map into the R8_UINT decode target
// each decoded texel is 0xFF if that region of that mip was sampled, 0 otherwise
//-----------------------------------------------------------------------------
void Streaming::InternalResources::ResolveFeedbackMipRegionUsed(ID3D12GraphicsCommandList1* out_pCmdList, ID3D12Resource* in_pDecodeTarget)
{
    out_pCmdList->ResolveSubresourceRegion(
        in_pDecodeTarget,
        UINT_MAX,            // UINT_MAX source & dest: decode all subresources at once
        0, 0,
        m_feedbackResourceMipRegionUsed.Get(),
        UINT_MAX,
        nullptr,
        DXGI_FORMAT_R8_UINT, // decode format must be R8_UINT
        D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK
    );
}

//-----------------------------------------------------------------------------
// copy the used portion (region grid) of each standard mip of the decode target to the cpu-readable buffer
//-----------------------------------------------------------------------------
void Streaming::InternalResources::ReadbackFeedbackMipRegionUsed(ID3D12GraphicsCommandList* out_pCmdList, ID3D12Resource* in_pDecodeTarget, UINT in_index)
{
    ID3D12Resource* pResolvedReadback = m_resolvedReadbackMipRegionUsed[in_index].Get();

    for (UINT s = 0; s < (UINT)m_mipRegionUsedLayout.size(); s++)
    {
        const auto& layout = m_mipRegionUsedLayout[s];
        const D3D12_BOX srcBox{ 0, 0, 0, layout.Footprint.Width, layout.Footprint.Height, 1 };

        D3D12_TEXTURE_COPY_LOCATION srcLocation = CD3DX12_TEXTURE_COPY_LOCATION(in_pDecodeTarget, s);
        D3D12_TEXTURE_COPY_LOCATION dstLocation = CD3DX12_TEXTURE_COPY_LOCATION(pResolvedReadback, layout);

        out_pCmdList->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, &srcBox);
    }
}

//-----------------------------------------------------------------------------
// write command to resolve the opaque feedback to a min-mip feedback map
//-----------------------------------------------------------------------------
#if RESOLVE_TO_TEXTURE
void Streaming::InternalResources::ResolveFeedback(ID3D12GraphicsCommandList1* out_pCmdList, UINT)
{
    auto resolveDest = m_resolvedResource.Get();
#else
void Streaming::InternalResources::ResolveFeedback(ID3D12GraphicsCommandList1 * out_pCmdList, UINT in_index)
{
    auto resolveDest = m_resolvedReadback[in_index].Get();
#endif

    // resolve the min mip map
    // can resolve directly to a host readable buffer
    out_pCmdList->ResolveSubresourceRegion(
        resolveI Dest,
        0,                   // decode target only has 1 layer (or is a buffer)
        0, 0,
        m_feedbackResource.Get(),
        UINT_MAX,            // decode SrcSubresource must be UINT_MAX
        nullptr,             // src rect is not supported for min mip maps
        DXGI_FORMAT_R8_UINT, // decode format must be R8_UINT
        D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK
    );

}

#if RESOLVE_TO_TEXTURE
//-----------------------------------------------------------------------------
// write command to copy GPU resolved feedback to CPU readable readback buffer
//-----------------------------------------------------------------------------
void Streaming::InternalResources::ReadbackFeedback(ID3D12GraphicsCommandList* out_pCmdList, UINT in_index)
{
    ID3D12Resource* pResolvedReadback = m_resolvedReadback[in_index].Get();
    auto srcDesc = m_resolvedResource->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{ 0,
        {srcDesc.Format, (UINT)srcDesc.Width, srcDesc.Height, 1, (UINT)srcDesc.Width } };
    layout.Footprint.RowPitch = (layout.Footprint.RowPitch + 0x0ff) & ~0x0ff;

    D3D12_TEXTURE_COPY_LOCATION srcLocation = CD3DX12_TEXTURE_COPY_LOCATION(m_resolvedResource.Get(), 0);
    D3D12_TEXTURE_COPY_LOCATION dstLocation = CD3DX12_TEXTURE_COPY_LOCATION(pResolvedReadback, layout);

    out_pCmdList->CopyTextureRegion(
        &dstLocation,
        0, 0, 0,
        &srcLocation,
        nullptr);
}
#endif

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
void Streaming::InternalResources::NameStreamingTexture()
{
    static UINT m_streamingResourceID = 0;

    std::wstringstream name;
    name << "m_streamingTexture" << m_streamingResourceID++;
    m_tiledResource->SetName(name.str().c_str());
}
