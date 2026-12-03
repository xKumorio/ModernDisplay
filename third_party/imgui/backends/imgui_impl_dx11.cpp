// Dear ImGui: Renderer Backend for DirectX11 (Precompiled fxc shaders, zero d3dcompiler dependency)
#include "imgui.h"
#include "imgui_impl_dx11.h"

#include <d3d11.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "imgui_vs_bc.h"
#include "imgui_ps_bc.h"

namespace {

struct ImGui_ImplDX11_Data {
	ID3D11Device             *pd3dDevice = nullptr;
	ID3D11DeviceContext      *pd3dDeviceContext = nullptr;
	ID3D11Buffer             *pVB = nullptr;
	ID3D11Buffer             *pIB = nullptr;
	ID3D11VertexShader       *pVertexShader = nullptr;
	ID3D11InputLayout        *pInputLayout = nullptr;
	ID3D11Buffer             *pVertexConstantBuffer = nullptr;
	ID3D11PixelShader        *pPixelShader = nullptr;
	ID3D11SamplerState       *pFontSampler = nullptr;
	ID3D11ShaderResourceView *pFontTextureView = nullptr;
	ID3D11RasterizerState    *pRasterizerState = nullptr;
	ID3D11BlendState         *pBlendState = nullptr;
	ID3D11DepthStencilState  *pDepthStencilState = nullptr;
	int                       VertexBufferSize = 5000;
	int                       IndexBufferSize = 10000;
};

struct VertexConstantBuffer {
	float mvp[4][4];
};

static ImGui_ImplDX11_Data *GetBackendData()
{
	return ImGui::GetCurrentContext() ? (ImGui_ImplDX11_Data *)ImGui::GetIO().BackendRendererUserData : nullptr;
}

template <typename T>
static inline void SafeRel(T *&p)
{
	if (p) { p->Release(); p = nullptr; }
}

static bool CreateFontsTexture()
{
	ImGuiIO &io = ImGui::GetIO();
	ImGui_ImplDX11_Data *bd = GetBackendData();
	if (!bd || !bd->pd3dDevice) return false;

	unsigned char *pixels = nullptr;
	int width = 0, height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	if (!pixels || width <= 0 || height <= 0) return false;

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = (UINT)width;
	desc.Height = (UINT)height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA sub = {};
	sub.pSysMem = pixels;
	sub.SysMemPitch = (UINT)width * 4u;

	ID3D11Texture2D *tex = nullptr;
	if (FAILED(bd->pd3dDevice->CreateTexture2D(&desc, &sub, &tex)) || !tex)
		return false;

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = 1;

	SafeRel(bd->pFontTextureView);
	HRESULT hr = bd->pd3dDevice->CreateShaderResourceView(tex, &srvDesc, &bd->pFontTextureView);
	tex->Release();
	if (FAILED(hr) || !bd->pFontTextureView)
		return false;

	io.Fonts->SetTexID((ImTextureID)bd->pFontTextureView);
	return true;
}

static void SetupRenderState(ImDrawData *draw_data, ID3D11DeviceContext *ctx)
{
	ImGui_ImplDX11_Data *bd = GetBackendData();

	D3D11_VIEWPORT vp = {};
	vp.Width = draw_data->DisplaySize.x;
	vp.Height = draw_data->DisplaySize.y;
	vp.MinDepth = 0.0f;
	vp.MaxDepth = 1.0f;
	ctx->RSSetViewports(1, &vp);

	unsigned int stride = sizeof(ImDrawVert);
	unsigned int offset = 0;
	ctx->IASetInputLayout(bd->pInputLayout);
	ctx->IASetVertexBuffers(0, 1, &bd->pVB, &stride, &offset);
	ctx->IASetIndexBuffer(bd->pIB, sizeof(ImDrawIdx) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(bd->pVertexShader, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, &bd->pVertexConstantBuffer);
	ctx->PSSetShader(bd->pPixelShader, nullptr, 0);
	ctx->PSSetSamplers(0, 1, &bd->pFontSampler);
	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);
	ctx->CSSetShader(nullptr, nullptr, 0);

	const float blend_factor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->OMSetBlendState(bd->pBlendState, blend_factor, 0xFFFFFFFF);
	ctx->OMSetDepthStencilState(bd->pDepthStencilState, 0);
	ctx->RSSetState(bd->pRasterizerState);
}

} // namespace

bool ImGui_ImplDX11_CreateDeviceObjects()
{
	ImGui_ImplDX11_Data *bd = GetBackendData();
	if (!bd || !bd->pd3dDevice) return false;
	if (bd->pFontSampler) ImGui_ImplDX11_InvalidateDeviceObjects();

	if (FAILED(bd->pd3dDevice->CreateVertexShader(kImGuiVS, sizeof(kImGuiVS), nullptr, &bd->pVertexShader)))
		return false;

	D3D11_INPUT_ELEMENT_DESC local_layout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,   0, (UINT)offsetof(ImDrawVert, pos), D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,   0, (UINT)offsetof(ImDrawVert, uv),  D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, (UINT)offsetof(ImDrawVert, col), D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};
	if (FAILED(bd->pd3dDevice->CreateInputLayout(local_layout, 3, kImGuiVS, sizeof(kImGuiVS), &bd->pInputLayout)))
		return false;

	D3D11_BUFFER_DESC cbDesc = {};
	cbDesc.ByteWidth = sizeof(VertexConstantBuffer);
	cbDesc.Usage = D3D11_USAGE_DYNAMIC;
	cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (FAILED(bd->pd3dDevice->CreateBuffer(&cbDesc, nullptr, &bd->pVertexConstantBuffer)))
		return false;

	if (FAILED(bd->pd3dDevice->CreatePixelShader(kImGuiPS, sizeof(kImGuiPS), nullptr, &bd->pPixelShader)))
		return false;

	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (FAILED(bd->pd3dDevice->CreateBlendState(&blendDesc, &bd->pBlendState)))
		return false;

	D3D11_RASTERIZER_DESC rsDesc = {};
	rsDesc.FillMode = D3D11_FILL_SOLID;
	rsDesc.CullMode = D3D11_CULL_NONE;
	rsDesc.ScissorEnable = TRUE;
	rsDesc.DepthClipEnable = TRUE;
	if (FAILED(bd->pd3dDevice->CreateRasterizerState(&rsDesc, &bd->pRasterizerState)))
		return false;

	D3D11_DEPTH_STENCIL_DESC dsDesc = {};
	dsDesc.DepthEnable = FALSE;
	dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
	dsDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
	if (FAILED(bd->pd3dDevice->CreateDepthStencilState(&dsDesc, &bd->pDepthStencilState)))
		return false;

	D3D11_SAMPLER_DESC smpDesc = {};
	smpDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	smpDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	smpDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	smpDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	smpDesc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
	if (FAILED(bd->pd3dDevice->CreateSamplerState(&smpDesc, &bd->pFontSampler)))
		return false;

	return CreateFontsTexture();
}

void ImGui_ImplDX11_InvalidateDeviceObjects()
{
	ImGui_ImplDX11_Data *bd = GetBackendData();
	if (!bd || !bd->pd3dDevice) return;

	SafeRel(bd->pFontSampler);
	if (bd->pFontTextureView) {
		bd->pFontTextureView->Release();
		bd->pFontTextureView = nullptr;
		ImGui::GetIO().Fonts->SetTexID(0);
	}
	SafeRel(bd->pIB);
	SafeRel(bd->pVB);
	SafeRel(bd->pBlendState);
	SafeRel(bd->pDepthStencilState);
	SafeRel(bd->pRasterizerState);
	SafeRel(bd->pPixelShader);
	SafeRel(bd->pVertexConstantBuffer);
	SafeRel(bd->pInputLayout);
	SafeRel(bd->pVertexShader);
}

bool ImGui_ImplDX11_Init(ID3D11Device *device, ID3D11DeviceContext *device_context)
{
	ImGuiIO &io = ImGui::GetIO();
	IM_ASSERT(io.BackendRendererUserData == nullptr && "Already initialized a renderer backend!");

	auto *bd = IM_NEW(ImGui_ImplDX11_Data)();
	io.BackendRendererUserData = (void *)bd;
	io.BackendRendererName = "imgui_impl_dx11_md";
	io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;

	bd->pd3dDevice = device;
	bd->pd3dDeviceContext = device_context;
	if (bd->pd3dDevice) bd->pd3dDevice->AddRef();
	if (bd->pd3dDeviceContext) bd->pd3dDeviceContext->AddRef();
	return true;
}

void ImGui_ImplDX11_Shutdown()
{
	ImGui_ImplDX11_Data *bd = GetBackendData();
	if (!bd) return;
	ImGuiIO &io = ImGui::GetIO();

	ImGui_ImplDX11_InvalidateDeviceObjects();
	SafeRel(bd->pd3dDeviceContext);
	SafeRel(bd->pd3dDevice);

	io.BackendRendererName = nullptr;
	io.BackendRendererUserData = nullptr;
	io.BackendFlags &= ~ImGuiBackendFlags_RendererHasVtxOffset;
	IM_DELETE(bd);
}

void ImGui_ImplDX11_NewFrame()
{
	ImGui_ImplDX11_Data *bd = GetBackendData();
	if (!bd) return;
	if (!bd->pFontSampler)
		ImGui_ImplDX11_CreateDeviceObjects();
}

void ImGui_ImplDX11_RenderDrawData(ImDrawData *draw_data)
{
	if (!draw_data || draw_data->DisplaySize.x <= 0.0f || draw_data->DisplaySize.y <= 0.0f)
		return;

	ImGui_ImplDX11_Data *bd = GetBackendData();
	if (!bd || !bd->pd3dDevice || !bd->pd3dDeviceContext) return;
	ID3D11DeviceContext *ctx = bd->pd3dDeviceContext;

	if (!bd->pVB || bd->VertexBufferSize < draw_data->TotalVtxCount) {
		SafeRel(bd->pVB);
		bd->VertexBufferSize = draw_data->TotalVtxCount + 5000;
		D3D11_BUFFER_DESC desc = {};
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.ByteWidth = (UINT)bd->VertexBufferSize * (UINT)sizeof(ImDrawVert);
		desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(bd->pd3dDevice->CreateBuffer(&desc, nullptr, &bd->pVB)))
			return;
	}
	if (!bd->pIB || bd->IndexBufferSize < draw_data->TotalIdxCount) {
		SafeRel(bd->pIB);
		bd->IndexBufferSize = draw_data->TotalIdxCount + 10000;
		D3D11_BUFFER_DESC desc = {};
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.ByteWidth = (UINT)bd->IndexBufferSize * (UINT)sizeof(ImDrawIdx);
		desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(bd->pd3dDevice->CreateBuffer(&desc, nullptr, &bd->pIB)))
			return;
	}

	D3D11_MAPPED_SUBRESOURCE vtx_res = {}, idx_res = {};
	if (FAILED(ctx->Map(bd->pVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vtx_res)))
		return;
	if (FAILED(ctx->Map(bd->pIB, 0, D3D11_MAP_WRITE_DISCARD, 0, &idx_res))) {
		ctx->Unmap(bd->pVB, 0);
		return;
	}

	auto *vtx_dst = (ImDrawVert *)vtx_res.pData;
	auto *idx_dst = (ImDrawIdx *)idx_res.pData;
	for (int n = 0; n < draw_data->CmdListsCount; ++n) {
		const ImDrawList *cmd_list = draw_data->CmdLists[n];
		memcpy(vtx_dst, cmd_list->VtxBuffer.Data, (size_t)cmd_list->VtxBuffer.Size * sizeof(ImDrawVert));
		memcpy(idx_dst, cmd_list->IdxBuffer.Data, (size_t)cmd_list->IdxBuffer.Size * sizeof(ImDrawIdx));
		vtx_dst += cmd_list->VtxBuffer.Size;
		idx_dst += cmd_list->IdxBuffer.Size;
	}
	ctx->Unmap(bd->pVB, 0);
	ctx->Unmap(bd->pIB, 0);

	{
		D3D11_MAPPED_SUBRESOURCE cb_res = {};
		if (FAILED(ctx->Map(bd->pVertexConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &cb_res)))
			return;
		auto *cb = (VertexConstantBuffer *)cb_res.pData;
		const float L = draw_data->DisplayPos.x;
		const float R = draw_data->DisplayPos.x + draw_data->DisplaySize.x;
		const float T = draw_data->DisplayPos.y;
		const float B = draw_data->DisplayPos.y + draw_data->DisplaySize.y;
		const float mvp[4][4] = {
			{ 2.0f / (R - L),    0.0f,              0.0f, 0.0f },
			{ 0.0f,              2.0f / (T - B),    0.0f, 0.0f },
			{ 0.0f,              0.0f,              0.5f, 0.0f },
			{ (R + L) / (L - R), (T + B) / (B - T), 0.5f, 1.0f },
		};
		memcpy(&cb->mvp, mvp, sizeof(mvp));
		ctx->Unmap(bd->pVertexConstantBuffer, 0);
	}

	SetupRenderState(draw_data, ctx);

	int global_idx_offset = 0;
	int global_vtx_offset = 0;
	const ImVec2 clip_off = draw_data->DisplayPos;
	for (int n = 0; n < draw_data->CmdListsCount; ++n) {
		const ImDrawList *cmd_list = draw_data->CmdLists[n];
		for (int cmd_i = 0; cmd_i < cmd_list->CmdBuffer.Size; ++cmd_i) {
			const ImDrawCmd *pcmd = &cmd_list->CmdBuffer[cmd_i];
			if (pcmd->UserCallback) {
				if (pcmd->UserCallback == ImDrawCallback_ResetRenderState)
					SetupRenderState(draw_data, ctx);
				else
					pcmd->UserCallback(cmd_list, pcmd);
			} else {
				const ImVec2 clip_min(pcmd->ClipRect.x - clip_off.x, pcmd->ClipRect.y - clip_off.y);
				const ImVec2 clip_max(pcmd->ClipRect.z - clip_off.x, pcmd->ClipRect.w - clip_off.y);
				if (clip_max.x <= clip_min.x || clip_max.y <= clip_min.y)
					continue;
				const D3D11_RECT r = { (LONG)clip_min.x, (LONG)clip_min.y, (LONG)clip_max.x, (LONG)clip_max.y };
				ctx->RSSetScissorRects(1, &r);
				ID3D11ShaderResourceView *srv = (ID3D11ShaderResourceView *)pcmd->GetTexID();
				ctx->PSSetShaderResources(0, 1, &srv);
				ctx->DrawIndexed(pcmd->ElemCount, pcmd->IdxOffset + (UINT)global_idx_offset, (INT)(pcmd->VtxOffset + global_vtx_offset));
			}
		}
		global_idx_offset += cmd_list->IdxBuffer.Size;
		global_vtx_offset += cmd_list->VtxBuffer.Size;
	}

	ID3D11ShaderResourceView *nullSrv = nullptr;
	ctx->PSSetShaderResources(0, 1, &nullSrv);
}
