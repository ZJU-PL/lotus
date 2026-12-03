add_subdirectory(Backends)

add_subdirectory(Transform)
add_subdirectory(SymAbsAI)
add_subdirectory(Plasma)
add_subdirectory(Driver)
# Frontend implementations live under lib/Verification/Frontend/.
# Today this is the Boolean-program frontend consumed by NPA.
add_subdirectory(Frontend)
add_subdirectory(Analysis)
