test_first.close();
test_second.close();
if (surface_exists(layout_surface)) surface_free(layout_surface);
if (buffer_exists(layout_buffer)) buffer_delete(layout_buffer);
if (buffer_exists(readback_first)) buffer_delete(readback_first);
if (buffer_exists(readback_second)) buffer_delete(readback_second);
if ((test_staged_path != "") && file_exists(test_staged_path)) file_delete(test_staged_path);
