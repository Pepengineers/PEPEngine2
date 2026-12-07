cbuffer Fog : register(b0) { float3 FogColor; };
Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> Layer : register(t1);
RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)]
void Composite(uint2 pixel : SV_DispatchThreadID)
{
    uint2 size;
    Output.GetDimensions(size.x, size.y);
    if (any(pixel >= size)) return;
    float4 scene = SceneColor[pixel];
    float4 layer = Layer[pixel];
#ifdef HEIGHT_FOG
    layer = float4(FogColor * layer.r, layer.r);
#endif
    Output[pixel] = float4(scene.rgb * (1 - layer.a) + layer.rgb, scene.a);
}
