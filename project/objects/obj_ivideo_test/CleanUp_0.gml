test_first.close();
test_second.close();
if (surface_exists(layout_surface)) surface_free(layout_surface);
if (buffer_exists(layout_buffer)) buffer_delete(layout_buffer);
if (buffer_exists(native_buffer)) buffer_delete(native_buffer);
if ((test_staged_path != "") && file_exists(test_staged_path)) file_delete(test_staged_path);
