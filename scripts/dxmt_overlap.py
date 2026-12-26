# SPDX-License-Identifier: GPL-2.0-or-later
"""Use a transient GPU buffer for overlapping D3D11 copies on iOS."""
from pathlib import Path
import sys
from dxmt_ios_memory import edit


def patch(root):
    src=root/'src/d3d11/d3d11_context_impl.cpp'
    marker='          if (Forget_sRGB(dst_format) != Forget_sRGB(src_format)) {'
    edit(src,[(marker,'''          // D3D11.1 CopyWithOverlap is advertised by this driver. Metal
          // direct blits cannot safely overlap. Snapshot the rectangle
          // using the same GPU-only copy pair as a format reinterpretation.
          const bool identical = cmd.pSrc == cmd.pDst && cmd.SrcSubresource == cmd.DstSubresource;
          const auto intersects = [](uint64_t a, uint64_t b, uint64_t len) {
            return (a < b ? b-a : a-b) < len;
          };
          const bool overlap = identical &&
              intersects(cmd.SrcOrigin.x, cmd.DstOrigin.x, cmd.SrcSize.width) &&
              intersects(cmd.SrcOrigin.y, cmd.DstOrigin.y, cmd.SrcSize.height) &&
              intersects(cmd.SrcOrigin.z, cmd.DstOrigin.z, cmd.SrcSize.depth);
          if (overlap && cmd.SrcOrigin.x == cmd.DstOrigin.x && cmd.SrcOrigin.y == cmd.DstOrigin.y &&
              cmd.SrcOrigin.z == cmd.DstOrigin.z) return;
          const bool stage = overlap && src_->sampleCount() == 1 &&
              !(cmd.SrcFormat.Flag & (MTL_DXGI_FORMAT_EMULATED_BC | MTL_DXGI_FORMAT_EMULATED_D24)) &&
              cmd.SrcFormat.BytesPerTexel && !DepthStencilPlanarFlags(src_format);
          if (stage || Forget_sRGB(dst_format) != Forget_sRGB(src_format)) {''')])
    text=src.read_text()
    start=text.index('// D3D11.1 CopyWithOverlap')
    end=text.index('auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>',start)
    section=text[start:end]
    a='            bytes_total = bytes_per_image * cmd.SrcSize.depth;'
    b='            auto [buffer, offset] = enc.allocateTempBuffer(bytes_total, 256);'
    assert section.count(a)==section.count(b)==1
    section=section.replace(a,'''            if (stage) {
              auto rows = bytes_per_image / bytes_per_row;
              bytes_per_row = (bytes_per_row+255u) & ~size_t(255u);
              bytes_per_image = rows * bytes_per_row;
            }
'''+a).replace(b,b+'\n            if (buffer == nullptr) { ERR("GPU copy scratch allocation failed"); return; }')
    src.write_text(text[:start]+section+text[end:])


if __name__=='__main__':
    patch(Path(sys.argv[1]))
