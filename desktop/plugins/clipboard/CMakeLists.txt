kdeconnect_add_plugin(kdeconnect_clipboard SOURCES clipboardplugin.cpp clipboardlistener.cpp)

target_link_libraries(kdeconnect_clipboard kdeconnectcore
    Qt::DBus
    KF6::GuiAddons
    ${kdeconnect_clipboard_WL_LINK_LIBS}
)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(kdeconnect_clipboard PRIVATE clipboardportal.cpp)
    target_link_libraries(kdeconnect_clipboard KF6::ConfigCore)
endif()

install(FILES "kdeconnect_clipboard_config.qml" DESTINATION ${KDE_INSTALL_DATADIR}/kdeconnect)
