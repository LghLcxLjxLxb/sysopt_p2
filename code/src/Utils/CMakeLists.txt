add_library(Utils SHARED
    Utils.cpp  
)

target_link_libraries(Utils PRIVATE 
    stdc++fs
)

add_library(CommandPattern SHARED
    CommandPattern.cpp
)
