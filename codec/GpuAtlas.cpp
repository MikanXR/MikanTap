#include "GpuAtlas.h"

#include <windows.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace mikantap
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr UINT k_nvidiaVendorId= 0x10DE;
constexpr UINT k_amdVendorId= 0x1002;
constexpr UINT k_intelVendorId= 0x8086;

// How many tile samples past the drawn ones take their depth, as in Atlas.cpp
constexpr int k_fillReach= 12;

std::string describeResult(const char* what, HRESULT result)
{
	char text[160];

	std::snprintf(text, sizeof(text), "%s failed (0x%08lX)", what, static_cast<unsigned long>(result));
	return text;
}

// -- GpuContext ----

class GpuContextImpl final : public GpuContext
{
public:
	bool open(GpuAdapter adapter, std::string& error)
	{
		const D3D_FEATURE_LEVEL levels[]= {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		HRESULT result= E_FAIL;

		if (adapter == GpuAdapter::software)
		{
			result= D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
									  2, D3D11_SDK_VERSION, &m_device, nullptr, &m_context);
			m_description= "software rasterizer";
		}
		else
		{
			ComPtr<IDXGIAdapter1> chosen= chooseHardwareAdapter();

			if (!chosen)
			{
				error= "no graphics adapter";
				return false;
			}

			result= D3D11CreateDevice(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
									  levels, 2, D3D11_SDK_VERSION, &m_device, nullptr, &m_context);
		}

		if (FAILED(result))
		{
			error= describeResult("making the Direct3D 11 device", result);
			return false;
		}

		ComPtr<ID3D11Multithread> multithread;

		if (SUCCEEDED(m_context.As(&multithread)))
		{
			multithread->SetMultithreadProtected(TRUE);
		}

		return true;
	}

	ID3D11Device* getDevice() const override { return m_device.Get(); }
	ID3D11DeviceContext* getContext() const override { return m_context.Get(); }
	std::string describe() const override { return m_description; }

private:
	// The best of the hardware adapters by maker, and its name
	ComPtr<IDXGIAdapter1> chooseHardwareAdapter()
	{
		ComPtr<IDXGIFactory1> factory;
		ComPtr<IDXGIAdapter1> chosen;
		int chosenRank= 0;

		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		{
			return chosen;
		}

		for (UINT index= 0;; index++)
		{
			ComPtr<IDXGIAdapter1> adapter;
			DXGI_ADAPTER_DESC1 description= {};

			if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND)
			{
				break;
			}

			if (FAILED(adapter->GetDesc1(&description)) || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
			{
				continue;
			}

			const int rank=
				description.VendorId == k_nvidiaVendorId
					? 4
					: (description.VendorId == k_amdVendorId ? 3 : (description.VendorId == k_intelVendorId ? 2 : 1));

			if (rank > chosenRank)
			{
				char name[160]= {};

				WideCharToMultiByte(CP_UTF8, 0, description.Description, -1, name, int(sizeof(name)) - 1, nullptr,
									nullptr);
				chosen= adapter;
				chosenRank= rank;
				m_description= name;
			}
		}

		return chosen;
	}

	ComPtr<ID3D11Device> m_device;
	ComPtr<ID3D11DeviceContext> m_context;
	std::string m_description;
};

// -- The shaders ----

// The numbers here are Atlas.cpp's: BT.709 limited range in 16.16 fixed point,
// 219 / 255 for alpha and shadow, 16 runs of the fine wave, four base 255
// digits of depth, and 0.999 as the depth that holds no surface.
const char k_shaderSource[]= R"hlsl(
cbuffer Params : register(b0)
{
	uint pictureWidth;
	uint pictureHeight;
	uint tileWidth;
	uint tileHeight;
	uint colorWidth;
	uint colorHeight;
	uint depthWidth;
	uint depthHeight;
	uint shadowHeight;
	uint shadowStep;
	uint hasStrip;
	uint hasShadow;
	uint isColorExact;
	uint padding0;
	uint padding1;
	uint padding2;
};

Texture2D<float4> colorTexture : register(t0);
Texture2D<float4> depthTexture : register(t1);
Texture2D<float4> shadowTexture : register(t2);
Texture2D<float2> tileTexture : register(t3);
SamplerState linearClamp : register(s0);

float4 vsMain(uint id : SV_VertexID) : SV_Position
{
	float2 corner= float2((id << 1) & 2, id & 2);
	return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

// The picture's pixel, which is the texture's own when the two are one size
float4 colorAt(uint x, uint y)
{
	if (isColorExact != 0)
	{
		return colorTexture.Load(int3(x, y, 0));
	}

	float2 uv= (float2(x, y) + 0.5) / float2(pictureWidth, pictureHeight);
	return colorTexture.SampleLevel(linearClamp, uv, 0);
}

// A channel's byte. A texture's own pixel gives it exactly, and a scaled one
// gives the nearest.
int3 bytesOf(float3 color)
{
	return int3(color * 255.0 + 0.5);
}

int byteOf(float value)
{
	return int(value * 255.0 + 0.5);
}

// A code value as the target stores it. The quarter keeps it clear of the
// point where the card rounds, whichever way the card rounds.
float storedCode(int code)
{
	return (float(code) + 0.25) / 255.0;
}

// Atlas.cpp's unitToLuma, in the same order of operations
float lumaOfUnit(float unit)
{
	precise float scaled= saturate(unit) * 219.0;
	precise float code= 16.0 + scaled;
	precise float rounded= code + 0.5;

	return storedCode(int(rounded));
}

// 16 + value * 219 / 255, in the fixed point Atlas.cpp uses
float lumaOfByte(int value)
{
	return storedCode((56284 * value + (16 << 16) + (1 << 15)) >> 16);
}

float psLuma(float4 position : SV_Position) : SV_Target
{
	uint x= uint(position.x);
	uint y= uint(position.y);

	if (y < pictureHeight)
	{
		if (x < pictureWidth)
		{
			int3 color= bytesOf(colorAt(x, y).rgb);
			return storedCode((11966 * color.r + 40254 * color.g + 4064 * color.b + (16 << 16) + (1 << 15)) >> 16);
		}

		return lumaOfByte(byteOf(colorAt(x - pictureWidth, y).a));
	}

	if (hasStrip == 0)
	{
		return storedCode(16);
	}

	uint tileY= y - pictureHeight;
	uint tile= x / tileWidth;
	uint tileX= x - tile * tileWidth;

	if (tile < 2)
	{
		precise float depth= tileTexture.Load(int3(tileX, tileY, 0)).r;

		if (tile == 1)
		{
			precise float phase= depth * 16.0;
			int run= int(phase);
			precise float along= phase - float(run);

			depth= (run & 1) == 0 ? along : 1.0 - along;
		}

		return lumaOfUnit(depth);
	}

	if (tile == 2)
	{
		if (hasShadow == 0)
		{
			return storedCode(235);
		}

		uint shadowX= (tileX * shadowStep) >> 16;
		uint shadowY= tileY * shadowHeight / tileHeight;

		return lumaOfByte(byteOf(shadowTexture.Load(int3(shadowX, shadowY, 0)).r));
	}

	return storedCode(16);
}

float2 psChroma(float4 position : SV_Position) : SV_Target
{
	uint x= uint(position.x);
	uint y= uint(position.y);

	if (y < pictureHeight / 2 && x < pictureWidth / 2)
	{
		// The sums of a 2 by 2 block carry two more bits than one pixel does.
		int3 sum= bytesOf(colorAt(x * 2, y * 2).rgb) + bytesOf(colorAt(x * 2 + 1, y * 2).rgb)
				  + bytesOf(colorAt(x * 2, y * 2 + 1).rgb) + bytesOf(colorAt(x * 2 + 1, y * 2 + 1).rgb);
		int cb= (-6596 * sum.r - 22188 * sum.g + 28784 * sum.b + (128 << 18) + (1 << 17)) >> 18;
		int cr= (28784 * sum.r - 26145 * sum.g - 2639 * sum.b + (128 << 18) + (1 << 17)) >> 18;

		return float2(storedCode(cb), storedCode(cr));
	}

	return float2(storedCode(128), storedCode(128));
}

// The picture as it is, for showing to a person
float4 psPreview(float4 position : SV_Position) : SV_Target
{
	return colorAt(uint(position.x), uint(position.y));
}

// A packed depth's bytes as one number that orders as the depth does
uint keyOf(float4 value)
{
	uint4 bytes= uint4(value * 255.0 + 0.5);
	return (bytes.r << 24) | (bytes.g << 16) | (bytes.b << 8) | bytes.a;
}

float depthOfKey(uint key)
{
	uint digits= (((key >> 24) * 255 + ((key >> 16) & 255)) * 255 + ((key >> 8) & 255)) * 255 + (key & 255);
	return float(digits) * (1.0 / 4228250625.0);
}

// A tile sample from its block of the depth texture: the nearest pixel the
// client drew color on and a mark that it is filled, else the block's own
// nearest and no mark.
float2 psDepthBlock(float4 position : SV_Position) : SV_Target
{
	uint x= uint(position.x);
	uint y= uint(position.y);
	uint firstRow= y * depthHeight / tileHeight;
	uint endRow= max(firstRow + 1, (y + 1) * depthHeight / tileHeight);
	uint firstColumn= x * depthWidth / tileWidth;
	uint endColumn= max(firstColumn + 1, (x + 1) * depthWidth / tileWidth);
	uint nearestAny= 0xFFFFFFFFu;
	uint nearestDrawn= 0xFFFFFFFFu;

	[loop] for (uint row= firstRow; row < endRow; row++)
	{
		uint colorRow= row * colorHeight / depthHeight;

		[loop] for (uint column= firstColumn; column < endColumn; column++)
		{
			uint key= keyOf(depthTexture.Load(int3(column, row, 0)));
			float alpha= colorTexture.Load(int3(column * colorWidth / depthWidth, colorRow, 0)).a;

			nearestAny= min(nearestAny, key);

			if (alpha * 255.0 >= 0.5)
			{
				nearestDrawn= min(nearestDrawn, key);
			}
		}
	}

	precise float drawnDepth= nearestDrawn == 0xFFFFFFFFu ? 1.0 : depthOfKey(nearestDrawn);

	if (drawnDepth < 0.999)
	{
		return float2(drawnDepth, 1.0);
	}

	return float2(min(1.0, depthOfKey(nearestAny)), 0.0);
}

// One pass of the fill: a sample not yet filled that touches filled ones takes
// their average, from the state the pass began with.
float2 psDepthFill(float4 position : SV_Position) : SV_Target
{
	int x= int(position.x);
	int y= int(position.y);
	float2 current= tileTexture.Load(int3(x, y, 0));

	if (current.g > 0.5)
	{
		return current;
	}

	precise float sum= 0.0;
	int count= 0;
	float2 neighbor;

	if (x > 0)
	{
		neighbor= tileTexture.Load(int3(x - 1, y, 0));

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (x + 1 < int(tileWidth))
	{
		neighbor= tileTexture.Load(int3(x + 1, y, 0));

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (y > 0)
	{
		neighbor= tileTexture.Load(int3(x, y - 1, 0));

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (y + 1 < int(tileHeight))
	{
		neighbor= tileTexture.Load(int3(x, y + 1, 0));

		if (neighbor.g > 0.5)
		{
			sum+= neighbor.r;
			count++;
		}
	}

	if (count > 0)
	{
		return float2(sum / float(count), 1.0);
	}

	return current;
}
)hlsl";

// The constant buffer, in the order the shader declares it
struct ShaderParams
{
	uint32_t pictureWidth;
	uint32_t pictureHeight;
	uint32_t tileWidth;
	uint32_t tileHeight;
	uint32_t colorWidth;
	uint32_t colorHeight;
	uint32_t depthWidth;
	uint32_t depthHeight;
	uint32_t shadowHeight;
	uint32_t shadowStep;
	uint32_t hasStrip;
	uint32_t hasShadow;
	uint32_t isColorExact;
	uint32_t padding[3];
};

// The format a texture is read in, which is never an sRGB one: the bytes are
// wanted as they are. Unknown for a format the pass cannot read.
DXGI_FORMAT readFormatOf(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return DXGI_FORMAT_B8G8R8X8_UNORM;
	default:
		return DXGI_FORMAT_UNKNOWN;
	}
}

bool isTypedSrgb(DXGI_FORMAT format)
{
	return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
		   || format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

// -- GpuAtlas ----

class GpuAtlasImpl final : public GpuAtlas
{
public:
	explicit GpuAtlasImpl(GpuContext& context)
		: m_device(context.getDevice())
		, m_context(context.getContext())
	{
	}

	bool open(std::string& error)
	{
		ComPtr<ID3DBlob> vertexCode;

		if (!compile("vsMain", "vs_5_0", vertexCode, error))
		{
			return false;
		}

		HRESULT result= m_device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(),
													 nullptr, &m_vertex);

		if (FAILED(result))
		{
			error= describeResult("making the vertex shader", result);
			return false;
		}

		if (!makePixelShader("psLuma", m_luma, error) || !makePixelShader("psChroma", m_chroma, error)
			|| !makePixelShader("psDepthBlock", m_depthBlock, error)
			|| !makePixelShader("psDepthFill", m_depthFill, error) || !makePixelShader("psPreview", m_preview, error))
		{
			return false;
		}

		D3D11_BUFFER_DESC buffer= {};
		buffer.ByteWidth= sizeof(ShaderParams);
		buffer.Usage= D3D11_USAGE_DEFAULT;
		buffer.BindFlags= D3D11_BIND_CONSTANT_BUFFER;

		D3D11_SAMPLER_DESC sampler= {};
		sampler.Filter= D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU= D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.AddressV= D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.AddressW= D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD= D3D11_FLOAT32_MAX;

		D3D11_RASTERIZER_DESC rasterizer= {};
		rasterizer.FillMode= D3D11_FILL_SOLID;
		rasterizer.CullMode= D3D11_CULL_NONE;
		rasterizer.DepthClipEnable= TRUE;

		if (FAILED(result= m_device->CreateBuffer(&buffer, nullptr, &m_params))
			|| FAILED(result= m_device->CreateSamplerState(&sampler, &m_sampler))
			|| FAILED(result= m_device->CreateRasterizerState(&rasterizer, &m_rasterizer)))
		{
			error= describeResult("making the atlas pass's state", result);
			return false;
		}

		return true;
	}

	bool render(StreamLayout layout, const GpuAtlasSources& sources, const GpuAtlasSize& size,
				ID3D11RenderTargetView* lumaTarget, ID3D11RenderTargetView* chromaTarget, std::string& error) override
	{
		const bool isClient= layout == StreamLayout::client;

		if (sources.color == nullptr || lumaTarget == nullptr || chromaTarget == nullptr || size.pictureWidth <= 0
			|| size.pictureHeight <= 0)
		{
			error= "the atlas pass was given no picture";
			return false;
		}

		Source color;
		Source depth;
		Source shadow;

		if (!prepare(0, sources.color, color, error)
			|| (isClient && sources.depth != nullptr && !prepare(1, sources.depth, depth, error))
			|| (isClient && sources.shadow != nullptr && !prepare(2, sources.shadow, shadow, error)))
		{
			return false;
		}

		const int tileWidth= size.pictureWidth / 2;
		const int tileHeight= size.pictureHeight / 2;

		ShaderParams params= {};
		params.pictureWidth= uint32_t(size.pictureWidth);
		params.pictureHeight= uint32_t(size.pictureHeight);
		params.tileWidth= uint32_t(tileWidth);
		params.tileHeight= uint32_t(tileHeight);
		params.colorWidth= color.width;
		params.colorHeight= color.height;
		params.depthWidth= depth.view ? depth.width : 1;
		params.depthHeight= depth.view ? depth.height : 1;
		params.shadowHeight= shadow.view ? shadow.height : 1;
		params.shadowStep=
			shadow.view ? uint32_t((uint64_t(shadow.width) << 16) / uint64_t(tileWidth > 0 ? tileWidth : 1)) : 0;
		params.hasStrip= isClient ? 1 : 0;
		params.hasShadow= shadow.view ? 1 : 0;
		// A picture trimmed by a few pixels is still the texture's own pixels.
		params.isColorExact= (color.width & ~3u) == (uint32_t(size.pictureWidth) & ~3u)
									 && (color.height & ~3u) == (uint32_t(size.pictureHeight) & ~3u)
								 ? 1
								 : 0;

		m_context->UpdateSubresource(m_params.Get(), 0, nullptr, &params, 0, 0);
		setState();

		ID3D11ShaderResourceView* tileView= nullptr;

		if (isClient)
		{
			if (!makeTiles(tileWidth, tileHeight, error))
			{
				return false;
			}

			if (depth.view)
			{
				// The block pass, then the fill passes from one tile texture to
				// the other and back
				draw(m_depthBlock.Get(), m_tiles[0].target.Get(), tileWidth, tileHeight,
					 {color.view.Get(), depth.view.Get(), nullptr, nullptr});

				for (int pass= 0; pass < k_fillReach; pass++)
				{
					const Tile& from= m_tiles[size_t(pass % 2)];
					const Tile& to= m_tiles[size_t((pass + 1) % 2)];

					draw(m_depthFill.Get(), to.target.Get(), tileWidth, tileHeight,
						 {nullptr, nullptr, nullptr, from.view.Get()});
				}

				tileView= m_tiles[size_t(k_fillReach % 2)].view.Get();
			}
			else
			{
				// No depth is no surface anywhere.
				const float noSurface[4]= {1.f, 0.f, 0.f, 0.f};

				m_context->ClearRenderTargetView(m_tiles[0].target.Get(), noSurface);
				tileView= m_tiles[0].view.Get();
			}
		}

		const std::array<ID3D11ShaderResourceView*, 4> views= {color.view.Get(), nullptr, shadow.view.Get(), tileView};

		draw(m_luma.Get(), lumaTarget, size.atlasWidth, size.atlasHeight, views);
		draw(m_chroma.Get(), chromaTarget, size.atlasWidth / 2, size.atlasHeight / 2, views);

		clearBindings();
		return true;
	}

	bool readPreview(ID3D11Texture2D* texture, int maxWidth, std::vector<uint8_t>& outPixels, int& outWidth,
					 int& outHeight, std::string& error) override
	{
		Source color;

		if (texture == nullptr || maxWidth <= 0 || !prepare(0, texture, color, error))
		{
			return false;
		}

		const int width= int(color.width) > maxWidth ? maxWidth : int(color.width);
		const int height= int(uint64_t(color.height) * uint64_t(width) / uint64_t(color.width));

		if (width <= 0 || height <= 0 || !makePreviewTextures(width, height, error))
		{
			return false;
		}

		ShaderParams params= {};
		params.pictureWidth= uint32_t(width);
		params.pictureHeight= uint32_t(height);
		params.isColorExact= uint32_t(width) == color.width ? 1 : 0;

		m_context->UpdateSubresource(m_params.Get(), 0, nullptr, &params, 0, 0);
		setState();
		draw(m_preview.Get(), m_previewTarget.Get(), width, height, {color.view.Get(), nullptr, nullptr, nullptr});
		clearBindings();

		m_context->CopyResource(m_previewStaging.Get(), m_previewTexture.Get());

		D3D11_MAPPED_SUBRESOURCE mapped= {};
		const HRESULT result= m_context->Map(m_previewStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped);

		if (FAILED(result))
		{
			error= describeResult("reading the preview back", result);
			return false;
		}

		outPixels.resize(size_t(width) * size_t(height) * 4);

		for (int row= 0; row < height; row++)
		{
			std::memcpy(outPixels.data() + size_t(row) * size_t(width) * 4,
						static_cast<const uint8_t*>(mapped.pData) + size_t(row) * mapped.RowPitch, size_t(width) * 4);
		}

		m_context->Unmap(m_previewStaging.Get(), 0);
		outWidth= width;
		outHeight= height;
		return true;
	}

private:
	// A texture as the shaders read it
	struct Source
	{
		ComPtr<ID3D11ShaderResourceView> view;
		uint32_t width= 0;
		uint32_t height= 0;
	};

	// A tile texture of depth and a filled mark, as a target and as a texture
	struct Tile
	{
		ComPtr<ID3D11Texture2D> texture;
		ComPtr<ID3D11RenderTargetView> target;
		ComPtr<ID3D11ShaderResourceView> view;
	};

	bool compile(const char* entry, const char* profile, ComPtr<ID3DBlob>& outCode, std::string& error)
	{
		ComPtr<ID3DBlob> messages;
		// Strict IEEE arithmetic keeps the depth passes the same from one driver to the next.
		const HRESULT result=
			D3DCompile(k_shaderSource, sizeof(k_shaderSource) - 1, "GpuAtlas", nullptr, nullptr, entry, profile,
					   D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &outCode, &messages);

		if (FAILED(result))
		{
			error= std::string("compiling ") + entry + ": "
				   + (messages ? std::string(static_cast<const char*>(messages->GetBufferPointer()),
											 messages->GetBufferSize())
							   : describeResult("the compiler", result));
			return false;
		}

		return true;
	}

	bool makePixelShader(const char* entry, ComPtr<ID3D11PixelShader>& outShader, std::string& error)
	{
		ComPtr<ID3DBlob> code;

		if (!compile(entry, "ps_5_0", code, error))
		{
			return false;
		}

		const HRESULT result=
			m_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &outShader);

		if (FAILED(result))
		{
			error= describeResult("making a pixel shader", result);
			return false;
		}

		return true;
	}

	// A view of a texture's bytes as they are. A texture that cannot be viewed
	// so, because its format is an sRGB one or it was not made to be read by a
	// shader, is first copied into one of this pass's own that can.
	bool prepare(int slot, ID3D11Texture2D* texture, Source& outSource, std::string& error)
	{
		D3D11_TEXTURE2D_DESC description= {};

		texture->GetDesc(&description);

		const DXGI_FORMAT readFormat= readFormatOf(description.Format);

		if (readFormat == DXGI_FORMAT_UNKNOWN || description.SampleDesc.Count != 1)
		{
			error= "a texture is not 8 bits a channel in RGBA or BGRA order";
			return false;
		}

		ID3D11Texture2D* readable= texture;

		if (isTypedSrgb(description.Format) || (description.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
		{
			ComPtr<ID3D11Texture2D>& copy= m_copies[size_t(slot)];
			D3D11_TEXTURE2D_DESC copyDescription= {};

			if (copy)
			{
				copy->GetDesc(&copyDescription);
			}

			if (!copy || copyDescription.Width != description.Width || copyDescription.Height != description.Height
				|| copyDescription.Format != readFormat)
			{
				copyDescription= {};
				copyDescription.Width= description.Width;
				copyDescription.Height= description.Height;
				copyDescription.MipLevels= 1;
				copyDescription.ArraySize= 1;
				copyDescription.Format= readFormat;
				copyDescription.SampleDesc.Count= 1;
				copyDescription.Usage= D3D11_USAGE_DEFAULT;
				copyDescription.BindFlags= D3D11_BIND_SHADER_RESOURCE;

				const HRESULT result= m_device->CreateTexture2D(&copyDescription, nullptr, &copy);

				if (FAILED(result))
				{
					error= describeResult("making a texture to read from", result);
					return false;
				}
			}

			m_context->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, texture, 0, nullptr);
			readable= copy.Get();
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC view= {};
		view.Format= readFormat;
		view.ViewDimension= D3D11_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels= 1;

		const HRESULT result= m_device->CreateShaderResourceView(readable, &view, &outSource.view);

		if (FAILED(result))
		{
			error= describeResult("making a view of a texture", result);
			return false;
		}

		outSource.width= description.Width;
		outSource.height= description.Height;
		return true;
	}

	// Everything a pass needs but its shader, its target and its textures
	void setState()
	{
		m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		m_context->IASetInputLayout(nullptr);
		m_context->VSSetShader(m_vertex.Get(), nullptr, 0);
		m_context->RSSetState(m_rasterizer.Get());
		m_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
		m_context->OMSetDepthStencilState(nullptr, 0);
		m_context->PSSetConstantBuffers(0, 1, m_params.GetAddressOf());
		m_context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
	}

	// Nothing of a pass is left bound for whoever uses the context next.
	void clearBindings()
	{
		ID3D11ShaderResourceView* const noViews[4]= {};
		ID3D11RenderTargetView* const noTarget= nullptr;

		m_context->PSSetShaderResources(0, 4, noViews);
		m_context->OMSetRenderTargets(1, &noTarget, nullptr);
	}

	bool makePreviewTextures(int width, int height, std::string& error)
	{
		if (m_previewTexture && m_previewWidth == width && m_previewHeight == height)
		{
			return true;
		}

		D3D11_TEXTURE2D_DESC description= {};
		description.Width= UINT(width);
		description.Height= UINT(height);
		description.MipLevels= 1;
		description.ArraySize= 1;
		description.Format= DXGI_FORMAT_R8G8B8A8_UNORM;
		description.SampleDesc.Count= 1;
		description.Usage= D3D11_USAGE_DEFAULT;
		description.BindFlags= D3D11_BIND_RENDER_TARGET;

		m_previewTexture.Reset();
		m_previewTarget.Reset();
		m_previewStaging.Reset();

		HRESULT result= m_device->CreateTexture2D(&description, nullptr, &m_previewTexture);

		if (SUCCEEDED(result))
		{
			result= m_device->CreateRenderTargetView(m_previewTexture.Get(), nullptr, &m_previewTarget);
		}

		description.Usage= D3D11_USAGE_STAGING;
		description.BindFlags= 0;
		description.CPUAccessFlags= D3D11_CPU_ACCESS_READ;

		if (SUCCEEDED(result))
		{
			result= m_device->CreateTexture2D(&description, nullptr, &m_previewStaging);
		}

		if (FAILED(result))
		{
			m_previewTexture.Reset();
			error= describeResult("making the preview's textures", result);
			return false;
		}

		m_previewWidth= width;
		m_previewHeight= height;
		return true;
	}

	bool makeTiles(int tileWidth, int tileHeight, std::string& error)
	{
		if (m_tiles[0].texture && m_tileWidth == tileWidth && m_tileHeight == tileHeight)
		{
			return true;
		}

		D3D11_TEXTURE2D_DESC description= {};
		description.Width= UINT(tileWidth);
		description.Height= UINT(tileHeight);
		description.MipLevels= 1;
		description.ArraySize= 1;
		description.Format= DXGI_FORMAT_R32G32_FLOAT;
		description.SampleDesc.Count= 1;
		description.Usage= D3D11_USAGE_DEFAULT;
		description.BindFlags= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

		for (Tile& tile : m_tiles)
		{
			tile= Tile();

			HRESULT result= m_device->CreateTexture2D(&description, nullptr, &tile.texture);

			if (SUCCEEDED(result))
			{
				result= m_device->CreateRenderTargetView(tile.texture.Get(), nullptr, &tile.target);
			}

			if (SUCCEEDED(result))
			{
				result= m_device->CreateShaderResourceView(tile.texture.Get(), nullptr, &tile.view);
			}

			if (FAILED(result))
			{
				error= describeResult("making the depth tile textures", result);
				return false;
			}
		}

		m_tileWidth= tileWidth;
		m_tileHeight= tileHeight;
		return true;
	}

	// One pass over the whole of a target
	void draw(ID3D11PixelShader* shader, ID3D11RenderTargetView* target, int width, int height,
			  const std::array<ID3D11ShaderResourceView*, 4>& views)
	{
		// The last pass's views go first: a texture cannot be read while it is
		// the target.
		ID3D11ShaderResourceView* const noViews[4]= {};
		D3D11_VIEWPORT viewport= {};

		viewport.Width= float(width);
		viewport.Height= float(height);
		viewport.MaxDepth= 1.f;

		m_context->PSSetShaderResources(0, 4, noViews);
		m_context->OMSetRenderTargets(1, &target, nullptr);
		m_context->RSSetViewports(1, &viewport);
		m_context->PSSetShaderResources(0, 4, views.data());
		m_context->PSSetShader(shader, nullptr, 0);
		m_context->Draw(3, 0);
	}

	ID3D11Device* const m_device;
	ID3D11DeviceContext* const m_context;

	ComPtr<ID3D11VertexShader> m_vertex;
	ComPtr<ID3D11PixelShader> m_luma;
	ComPtr<ID3D11PixelShader> m_chroma;
	ComPtr<ID3D11PixelShader> m_depthBlock;
	ComPtr<ID3D11PixelShader> m_depthFill;
	ComPtr<ID3D11PixelShader> m_preview;
	ComPtr<ID3D11Buffer> m_params;
	ComPtr<ID3D11SamplerState> m_sampler;
	ComPtr<ID3D11RasterizerState> m_rasterizer;

	std::array<Tile, 2> m_tiles;
	int m_tileWidth= 0;
	int m_tileHeight= 0;
	// What a preview is drawn into and read back from
	ComPtr<ID3D11Texture2D> m_previewTexture;
	ComPtr<ID3D11RenderTargetView> m_previewTarget;
	ComPtr<ID3D11Texture2D> m_previewStaging;
	int m_previewWidth= 0;
	int m_previewHeight= 0;
	// This pass's own copies of color, depth and shadow, where one was needed
	std::array<ComPtr<ID3D11Texture2D>, 3> m_copies;
};
} // namespace

std::unique_ptr<GpuContext> GpuContext::create(GpuAdapter adapter, std::string& error)
{
	auto context= std::make_unique<GpuContextImpl>();

	if (!context->open(adapter, error))
	{
		return nullptr;
	}

	return context;
}

std::unique_ptr<GpuAtlas> GpuAtlas::create(GpuContext& context, std::string& error)
{
	auto atlas= std::make_unique<GpuAtlasImpl>(context);

	if (!atlas->open(error))
	{
		return nullptr;
	}

	return atlas;
}

bool GpuAtlas::getSize(StreamLayout layout, int colorWidth, int colorHeight, int maxPictureWidth, GpuAtlasSize& outSize)
{
	if (colorWidth <= 0 || colorHeight <= 0)
	{
		return false;
	}

	int width= colorWidth;
	int height= colorHeight;
	const int widest= maxPictureWidth > 0 && maxPictureWidth < k_maxPictureWidth ? maxPictureWidth : k_maxPictureWidth;

	if (width > widest)
	{
		height= height * widest / width;
		width= widest;
	}

	const int trim= layout == StreamLayout::client ? ~3 : ~1;

	width&= trim;
	height&= trim;

	if (width <= 0 || height <= 0)
	{
		return false;
	}

	outSize.pictureWidth= width;
	outSize.pictureHeight= height;
	outSize.atlasWidth= width * 2;
	outSize.atlasHeight= layout == StreamLayout::client ? height + height / 2 : height;
	return true;
}
} // namespace mikantap
