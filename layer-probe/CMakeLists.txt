# layer_probe.c (display-app raw HID + diagnostics) stays right-half only.
if(CONFIG_ZMK_BLE AND CONFIG_SHIELD_LiNEA40_RIGHT AND CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/layer_probe.c)
endif()
# Custom input processors must also compile on the nemu-link dongle:
# in ESB mode the trackball chain (accel/rotate/scroll-accel) runs there.
if(CONFIG_ZMK_POINTING)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/input_processor_scroll_accel.c)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/input_processor_pointer_accel.c)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/input_processor_xy_rotate.c)
endif()
