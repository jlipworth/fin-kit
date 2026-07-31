add_library(finkit_portfolio)

target_sources(finkit_portfolio PUBLIC FILE_SET CXX_MODULES FILES
                                       portfolio.cppm)

target_link_libraries(finkit_portfolio PUBLIC finkit::types)

target_compile_features(finkit_portfolio PUBLIC cxx_std_20)

add_library(finkit::portfolio ALIAS finkit_portfolio)
