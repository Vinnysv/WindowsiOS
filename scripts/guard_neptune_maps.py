# SPDX-License-Identifier: GPL-2.0-or-later
"""Balance D3D11 Map calls that succeed without returning accessible memory."""
from pathlib import Path
import sys


def patch(text):
    def replace(before, after):
        nonlocal text
        if text.count(before) != 1:
            raise ValueError("unexpected Neptune source revision")
        text = text.replace(before, after)

    marker = '      /* A buffer bound to guest shmems may have mapped one of them: the'
    replace(marker, '''      /* A successful HRESULT alone does not give a CPU address.
       * Balance the backend's Map but never publish a null host mapping. */
      if (!mapped.pData) {
         PFN_ID3D11DeviceContext_Unmap finish =
            NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap,
                              npt_com_vtable(imm_ctx),
                              NPT_VTBL_ID3D11DeviceContext_Unmap);
         if (finish) finish(imm_ctx, resource, subresource);
         npt_log("map_resource: inaccessible D3D11 mapping");
         return NPT_E_FAIL;
      }

''' + marker)
    replace('if ((uint64_t)shmem_offset + byte_size > shmem_res->size) {',
            '''if (shmem_offset >= shmem_res->size ||
       byte_size > shmem_res->size - shmem_offset) {''')
    replace('      if ((access_flags & NPT_MAP_ACCESS_WRITE) && mapped.pData) {',
            '''      if (!mapped.pData) {
         unmap_fn(imm_ctx, resource, subresource);
         return NPT_E_FAIL;
      }
      if (access_flags & NPT_MAP_ACCESS_WRITE) {''')
    replace('   if ((entry->access_flags & NPT_MAP_ACCESS_WRITE) && !entry->external) {',
            '''   HRESULT copy_hr = NPT_S_OK;
   if ((entry->access_flags & NPT_MAP_ACCESS_WRITE) && !entry->external) {''')
    replace('      memcpy(entry->mapped_data, slot_src, (size_t)bound);',
            '''      /* The zero byte_size convention uses the original map length.
       * The current unmap slot may be smaller. Always finish the mapping. */
      if (!entry->mapped_data || bound > shmem_res->size - shmem_offset)
         copy_hr = NPT_E_FAIL;
      else if (bound)
         memcpy(entry->mapped_data, slot_src, (size_t)bound);''')
    for pad in ('   ', '      '):
        before = pad + 'npt_sync_map_remove(ctx, entry);\n' + pad + 'return NPT_S_OK;'
        replace(before, before.replace('return NPT_S_OK;', 'return copy_hr;'))
    return text


if __name__ == '__main__':
    unit = Path(sys.argv[1])
    unit.write_text(patch(unit.read_text(encoding="utf-8")), encoding="utf-8")
