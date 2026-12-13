// Only in TallyPerf, after timed requests. Read the published BGRA picture
// while playback is paused and compare with an independent software decode.
int checkSeekPixels(const PlaybackTexture& picture, const juce::File& expected)
{
    const int w = int(picture.width), h = int(picture.height);
    juce::MemoryBlock data;
    if (!expected.loadFileAsData(data) || data.getSize() != size_t(w*h*3/2))
        throw std::runtime_error("Missing seek oracle");
    ComPtr<ID3D11Device> device;
    picture.texture->GetDevice(&device);
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    D3D11_TEXTURE2D_DESC desc{};
    picture.texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.BindFlags = desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    checkHr(device->CreateTexture2D(&desc, nullptr, &staging), "Seek readback texture");
    if (picture.mutex->AcquireSync(1, 2000) != S_OK) throw std::runtime_error("Seek readback lock");
    context->CopyResource(staging.Get(), picture.texture.Get());
    checkHr(picture.mutex->ReleaseSync(1), "Seek readback release");
    D3D11_MAPPED_SUBRESOURCE mapped{};
    checkHr(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Seek readback");
    const auto* src = static_cast<const uint8_t*>(data.getData());
    int worst = 0;
    for (int y = 0; y < h; ++y)
    {
        const auto* row = static_cast<const uint8_t*>(mapped.pData) + mapped.RowPitch*y;
        for (int x = 0; x < w; ++x)
        {
            const auto chroma = [&](int plane)
            {
                const auto* p = src + w*h + plane*w*h/4;
                const int a=x/2, b=y/2, c=std::clamp(a+(x%2?1:-1),0,w/2-1), d=std::clamp(b+(y%2?1:-1),0,h/2-1);
                return ((9*p[b*w/2+a]+3*p[b*w/2+c]+3*p[d*w/2+a]+p[d*w/2+c])/16.-128.)/224.;
            };
            const double l=(src[y*w+x]-16.)/219., u=chroma(0), v=chroma(1);
            const double bgra[]{l+1.8556*u, l-.187324*u-.468124*v, l+1.5748*v, 1.};
            for(int i=0;i<4;++i)
                worst=std::max(worst,std::abs(int(std::clamp(bgra[i],0.,1.)*255.+.5)-row[4*x+i]));
        }
    }
    context->Unmap(staging.Get(), 0);
    return worst;
}
