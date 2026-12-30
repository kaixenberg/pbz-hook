// Force-included when compiling imgui_impl_dx12.cpp: MinGW's d3d12.h lacks this typedef.
#pragma once
#include <d3d12.h>

#ifndef PFN_D3D12_SERIALIZE_ROOT_SIGNATURE_DEFINED
#define PFN_D3D12_SERIALIZE_ROOT_SIGNATURE_DEFINED
typedef HRESULT(WINAPI* PFN_D3D12_SERIALIZE_ROOT_SIGNATURE)(const D3D12_ROOT_SIGNATURE_DESC* pRootSignature,
                                                             D3D_ROOT_SIGNATURE_VERSION Version, ID3DBlob** ppBlob,
                                                             ID3DBlob** ppErrorBlob);
#endif
