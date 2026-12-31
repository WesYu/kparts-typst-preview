cmake_minimum_required(VERSION 3.16)
project(typstpreviewpart VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network WebEngineWidgets WebSockets QuickWidgets)

add_library(typstpreviewpart MODULE
    typstpreviewpart.cpp
    typstpreviewpart.h
    typstpreviewpart.json
)
# The plugin file name should match the KPlugin Id ("typstpreviewpart").
set_target_properties(typstpreviewpart PROPERTIES PREFIX "")

# Teach Qt's automoc about the KF6 plugin factory macros, so the
# Q_PLUGIN_METADATA generated inside K_PLUGIN_CLASS_WITH_JSON gets moc'd.
set_property(TARGET typstpreviewpart PROPERTY AUTOMOC_MACRO_NAMES
    "Q_OBJECT" "Q_GADGET" "Q_NAMESPACE" "Q_NAMESPACE_EXPORT" "Q_GADGET_EXPORT" "Q_ENUM_NS"
    "K_PLUGIN_CLASS_WITH_JSON" "K_PLUGIN_FACTORY_WITH_JSON" "K_PLUGIN_CLASS" "K_PLUGIN_FACTORY"
)

# Normally the KF6 CMake packages are used. As a fallback for build
# environments that only provide KF6 headers and libraries without their CMake
# config files (for example an extracted RPM sysroot), pass
# -DKF6_SYSROOT=/path/to/usr to link against those files directly.
if(KF6_SYSROOT)
    file(GLOB KF6_INCLUDE_DIRS LIST_DIRECTORIES true "${KF6_SYSROOT}/include/KF6/*")
    target_include_directories(typstpreviewpart PRIVATE ${KF6_INCLUDE_DIRS})
    set(KF6_LINK_LIBRARIES
        "${KF6_SYSROOT}/lib64/libKF6Parts.so"
        "${KF6_SYSROOT}/lib64/libKF6CoreAddons.so"
        "${KF6_SYSROOT}/lib64/libKF6I18n.so"
        "${KF6_SYSROOT}/lib64/libKF6TextEditor.so"
    )
else()
    find_package(KF6Parts REQUIRED)
    find_package(KF6CoreAddons REQUIRED)
    find_package(KF6I18n REQUIRED)
    find_package(KF6TextEditor REQUIRED)
    set(KF6_LINK_LIBRARIES
        KF6::Parts
        KF6::CoreAddons
        KF6::I18n
        KF6::TextEditor
    )
endif()

target_link_libraries(typstpreviewpart PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Network
    Qt6::WebEngineWidgets
    Qt6::WebSockets
    Qt6::QuickWidgets
    ${KF6_LINK_LIBRARIES}
)

install(TARGETS typstpreviewpart
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/qt6/plugins/kf6/parts
)
