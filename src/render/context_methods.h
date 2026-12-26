// ID3D11DeviceContext's methods the modules hook: vtable slot (d3d11.h order, ID3D11DeviceContext1's from 115) and
// name.
#pragma once

#define QVFR_CONTEXT_METHODS(X)                                                                                     \
    X(7, VSSetConstantBuffers) X(8, PSSetShaderResources) X(9, PSSetShader) X(10, PSSetSamplers)                    \
    X(11, VSSetShader) X(12, DrawIndexed) X(13, Draw) X(14, Map) X(16, PSSetConstantBuffers)                        \
    X(17, IASetInputLayout) X(20, DrawIndexedInstanced) X(21, DrawInstanced) X(25, VSSetShaderResources)            \
    X(31, GSSetShaderResources) X(33, OMSetRenderTargets) X(34, OMSetRenderTargetsAndUnorderedAccessViews)          \
    X(38, DrawAuto) X(39, DrawIndexedInstancedIndirect) X(40, DrawInstancedIndirect) X(41, Dispatch)                \
    X(44, RSSetViewports) X(46, CopySubresourceRegion) X(47, CopyResource) X(50, ClearRenderTargetView)             \
    X(51, ClearUnorderedAccessViewUint) X(52, ClearUnorderedAccessViewFloat) X(53, ClearDepthStencilView)           \
    X(54, GenerateMips) X(57, ResolveSubresource) X(58, ExecuteCommandList) X(67, CSSetShaderResources)             \
    X(68, CSSetUnorderedAccessViews) X(119, VSSetConstantBuffers1) X(123, PSSetConstantBuffers1)
