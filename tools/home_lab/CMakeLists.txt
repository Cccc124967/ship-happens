include(EditorMenu.cmake)
relay_lab_entry(editor_entry)
get_filename_component(home_ui "${editor_entry}" DIRECTORY)
set(RELAY_HOME_UI "${home_ui}" PARENT_SCOPE)
