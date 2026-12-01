kdeconnect_add_plugin(kdeconnect_screenmirror SOURCES screenmirrorplugin.cpp audioplayer.cpp streamrelay.cpp)
target_link_libraries(kdeconnect_screenmirror kdeconnectcore Qt::DBus Qt::Network)
install(FILES kdeconnect_screenmirror_config.qml DESTINATION ${KDE_INSTALL_DATADIR}/kdeconnect)

find_package(Qt6 ${QT_MIN_VERSION} QUIET COMPONENTS Widgets)
pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil libswscale)
if (TARGET Qt::Widgets AND TARGET PkgConfig::FFMPEG)
    add_executable(kdeconnect-mirror viewer/main.cpp viewer/mirrorwindow.cpp viewer/mirrordrag.cpp viewer/mirrordragout.cpp viewer/dragcarry.cpp viewer/applauncherdialog.cpp viewer/kwinscript.cpp scrcpyprotocol.cpp videodecoder.cpp)
    target_link_libraries(kdeconnect-mirror Qt::Widgets Qt::DBus Qt::Network KF6::I18n PkgConfig::FFMPEG kdeconnectdbusinterfaces)
    install(TARGETS kdeconnect-mirror ${KDE_INSTALL_TARGETS_DEFAULT_ARGS})
    install(FILES viewer/org.kde.kdeconnect.mirror.desktop DESTINATION ${KDE_INSTALL_APPDIR})
else()
    message(STATUS "kdeconnect-mirror is not built: it needs Qt Widgets and FFmpeg (libavcodec, libavutil, libswscale)")
endif()

# Plays the phone's audio, in a process of its own: the audio backend can crash when an output device goes away
add_executable(kdeconnect-audio audiohelper/main.cpp)
target_link_libraries(kdeconnect-audio Qt::Core Qt::Multimedia)
install(TARGETS kdeconnect-audio ${KDE_INSTALL_TARGETS_DEFAULT_ARGS})

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
