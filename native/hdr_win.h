#pragma once
#include <d3d11.h>
#include <stdint.h>
#include <string.h>

static inline int hdr_convert_gpu(ID3D11DeviceContext *c, ID3D11ComputeShader *srgb_cs, ID3D11Buffer *srgb_k,
                                  ID3D11ShaderResourceView *src_srv, ID3D11UnorderedAccessView *dst_uav,
                                  float white, uint32_t ox, uint32_t oy, int rw, int rh, UINT slots) {
  D3D11_MAPPED_SUBRESOURCE kp;
  if (FAILED(c->Map(srgb_k, 0, D3D11_MAP_WRITE_DISCARD, 0, &kp))) return 0;
  struct { float inv_white; uint32_t ox; uint32_t oy; uint32_t has_hdr; } k = {1.0f / white, ox, oy, 0};
  memcpy(kp.pData, &k, sizeof k);
  c->Unmap(srgb_k, 0);
  ID3D11ShaderResourceView *srvs[3] = {src_srv, NULL, NULL};
  ID3D11UnorderedAccessView *uavs[1] = {dst_uav};
  ID3D11Buffer *ks[1] = {srgb_k};
  c->CSSetShader(srgb_cs, NULL, 0);
  c->CSSetShaderResources(0, slots, srvs);
  c->CSSetUnorderedAccessViews(0, 1, uavs, NULL);
  c->CSSetConstantBuffers(0, 1, ks);
  c->Dispatch((UINT)((rw + 15) / 16), (UINT)((rh + 15) / 16), 1);
  ID3D11ShaderResourceView *no_srv[3] = {NULL, NULL, NULL};
  ID3D11UnorderedAccessView *no_uav[1] = {NULL};
  c->CSSetShaderResources(0, slots, no_srv);
  c->CSSetUnorderedAccessViews(0, 1, no_uav, NULL);
  c->CSSetShader(NULL, NULL, 0);
  return 1;
}
