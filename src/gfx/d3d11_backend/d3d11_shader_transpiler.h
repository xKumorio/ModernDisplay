// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <d3d9.h>
#include <d3d11.h>
#include <stdint.h>
#include <string>
#include <vector>

struct D3D9InlineConst {
	uint32_t regIndex;
	float    val[4];
};

struct D3D9VsInputDecl {
	uint8_t  vReg;        // 0..15
	uint8_t  usage;       // D3DDECLUSAGE
	uint8_t  usageIndex;  // 0..15
};

struct TranspiledShader {
	bool                        isPixelShader = false;
	uint8_t                     majorVer = 0;
	uint8_t                     minorVer = 0;
	uint64_t                    hash = 0;
	std::vector<uint8_t>        dxbc;
	std::vector<D3D9InlineConst> inlineConsts;
	std::vector<D3D9VsInputDecl> vsInputs;
	uint32_t                    samplerMask = 0;
	uint32_t                    maxConstF = 256; // highest cN register + 1 (16-const aligned when !usesRelativeConst)
	bool                        usesRelativeConst = false;
	ID3D11VertexShader         *vs = nullptr;
	ID3D11PixelShader          *ps = nullptr;
};

// Compiles a D3D9 SM 1.x / 2.x / 3.x vertex or pixel shader bytecode stream to D3D11 DXBC + shader object.
// Results are cached by 64-bit bytecode hash for zero redundant compiles.
bool TranspileAndCompileD3D9Shader(ID3D11Device *dev, const DWORD *d3d9Bytecode, size_t dwordCount, TranspiledShader &out);
void ShutdownShaderTranspiler();
