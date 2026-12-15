# VEL OS's platform plug-in (M41): ports/qt/velos, copied to src/plugins/platforms/velos
qt_internal_add_plugin(QVelosIntegrationPlugin
    OUTPUT_NAME qvelos
    CLASS_NAME VelosIntegrationPlugin
    PLUGIN_TYPE platforms
    DEFAULT_IF ON
    SOURCES velos.cpp
    LIBRARIES Qt::Core Qt::CorePrivate Qt::Gui Qt::GuiPrivate
)
