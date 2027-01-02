# layer_probe.c: right half (BLE GATT + USB raw HID) and nemu-link dongle
# (USB raw HID only; BT parts are CONFIG_BT-guarded inside the file).
if((CONFIG_ZMK_BLE AND CONFIG_SHIELD_LiNEA40_RIGHT AND CONFIG_ZMK_SPLIT_ROLE_CENTRAL) OR CONFIG_BOARD_NEMU_LINK_DONGLE)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/layer_probe.c)
endif()
# Custom input processors must also compile on the nemu-link dongle:
# in ESB mode the trackball chain (accel/rotate/scroll-accel) runs there.
if(CONFIG_ZMK_POINTING)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/input_processor_scroll_accel.c)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/input_processor_pointer_accel.c)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/input_processor_xy_rotate.c)
endif()

# Persist BLE/ESB mode across reboots (both halves; dongle excluded
# because it has MODE_CONTROL, not MODE_SWITCH).
if(CONFIG_ZMK_NEMU_LINK_MODE_SWITCH)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/mode_persist.c)
endif()

# Central-locality bootloader behavior (dongle in 2.4GHz mode).
# Compiled on every target: the shared keymap references the node.
target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/behavior_central_bootloader.c)

# Connection-linked trackball rate (right half only: PMW3610 lives there).
if(CONFIG_PMW3610 AND CONFIG_ZMK_NEMU_LINK_MODE_SWITCH)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/trackball_rate.c)
endif()
