// Shaders DirectX 11 (SM 4.0) - YUV444P / YUV420P -> RGB na GPU (Win 7/10/11)
// Catmull-Rom Bicubic 5-tap em Y, U e V + Contrast-Adaptive Sharpening calibrado para texto

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}

cbuffer RenderParams : register(b0) {
    float2 texelSize;       // (1.0 / videoW, 1.0 / videoH)
    float  sharpenStrength; // 0.0 = off, ~0.50 = nitidez para texto
    float  isFullRange;     // 1.0 = Full Range (0..255), 0.0 = Limited (16..235)
    float2 videoSize;       // (videoW, videoH)
    float  useBicubic;      // 1.0 = Catmull-Rom 5-tap, 0.0 = 1:1 exato
    float  _pad0;
    float2 chromaSize;      // (chromaW, chromaH)
    float2 chromaTexelSize; // (1.0 / chromaW, 1.0 / chromaH)
};

Texture2D<float> texY : register(t0);
Texture2D<float> texU : register(t1);
Texture2D<float> texV : register(t2);
SamplerState sampLinear : register(s0);

float SampleCatmullRom(Texture2D<float> tex, float2 uv, float2 texSize, float2 invSize) {
    float2 samplePos = uv * texSize;
    float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
    float2 f = samplePos - texPos1;

    float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w3 = f * f * (-0.5f + 0.5f * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w12, 1e-5f);

    float2 texPos0  = (texPos1 - 1.0f) * invSize;
    float2 texPos3  = (texPos1 + 2.0f) * invSize;
    float2 texPos12 = (texPos1 + offset12) * invSize;

    float result = 0.0f;
    result += tex.Sample(sampLinear, float2(texPos12.x, texPos0.y))  * (w12.x * w0.y);
    result += tex.Sample(sampLinear, float2(texPos0.x,  texPos12.y)) * (w0.x  * w12.y);
    result += tex.Sample(sampLinear, float2(texPos12.x, texPos12.y)) * (w12.x * w12.y);
    result += tex.Sample(sampLinear, float2(texPos3.x,  texPos12.y)) * (w3.x  * w12.y);
    result += tex.Sample(sampLinear, float2(texPos12.x, texPos3.y))  * (w12.x * w3.y);

    float norm = (w12.x * w0.y) + (w0.x * w12.y) + (w12.x * w12.y) + (w3.x * w12.y) + (w12.x * w3.y);
    return saturate(result / max(norm, 1e-5f));
}

float4 PSMain(VSOut input) : SV_TARGET {
    float y, u, v;
    if (useBicubic > 0.5f) {
        y = SampleCatmullRom(texY, input.uv, videoSize, texelSize);
        u = SampleCatmullRom(texU, input.uv, chromaSize, chromaTexelSize) - 0.5f;
        v = SampleCatmullRom(texV, input.uv, chromaSize, chromaTexelSize) - 0.5f;
    } else {
        y = texY.Sample(sampLinear, input.uv);
        u = texU.Sample(sampLinear, input.uv) - 0.5f;
        v = texV.Sample(sampLinear, input.uv) - 0.5f;
    }

    // Contrast-Adaptive Sharpening (CAS) no canal Luma para nitidez de fontes sem halos
    if (sharpenStrength > 0.001f) {
        float yn = texY.Sample(sampLinear, input.uv + float2(0.0f, -texelSize.y));
        float ys = texY.Sample(sampLinear, input.uv + float2(0.0f,  texelSize.y));
        float yw = texY.Sample(sampLinear, input.uv + float2(-texelSize.x, 0.0f));
        float ye = texY.Sample(sampLinear, input.uv + float2( texelSize.x, 0.0f));

        float minY = min(y, min(min(yn, ys), min(yw, ye)));
        float maxY = max(y, max(max(yn, ys), max(yw, ye)));
        float amp = sqrt(saturate(min(minY, 1.0f - maxY) / max(maxY, 1e-4f)));
        float w = amp * sharpenStrength * 0.25f;
        float sharpY = (y + (y - 0.25f * (yn + ys + yw + ye)) * (sharpenStrength + w * 2.0f));
        y = clamp(sharpY, minY, maxY);
    }

    float3 rgb;
    if (isFullRange > 0.5f) {
        // BT.709 Full Range (0..255)
        rgb.r = y + 1.5748f * v;
        rgb.g = y - 0.187324f * u - 0.468124f * v;
        rgb.b = y + 1.8556f * u;
    } else {
        // BT.709 Limited Range (Y: 16..235, UV: 16..240)
        float ys_lim = (y - (16.0f / 255.0f)) * (255.0f / 219.0f);
        float us_lim = u * (255.0f / 224.0f);
        float vs_lim = v * (255.0f / 224.0f);
        rgb.r = ys_lim + 1.5748f * vs_lim;
        rgb.g = ys_lim - 0.187324f * us_lim - 0.468124f * vs_lim;
        rgb.b = ys_lim + 1.8556f * us_lim;
    }

    return float4(saturate(rgb), 1.0f);
}
