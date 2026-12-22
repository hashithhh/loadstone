add_executable(lodestone_killee killtest/killee.cc)
target_link_libraries(lodestone_killee PRIVATE lodestone)
target_include_directories(lodestone_killee PRIVATE common)

add_executable(lodestone_killtest killtest/killtest.cc)
target_include_directories(lodestone_killtest PRIVATE common)

add_executable(lodestone_bench_fsync bench/bench_fsync.cc)

add_executable(lodestone_recovery_bench bench/recovery_bench.cc)
target_link_libraries(lodestone_recovery_bench PRIVATE lodestone)
target_include_directories(lodestone_recovery_bench PRIVATE common)

add_executable(lodestone_hnsw_bench bench/hnsw_bench.cc)
target_link_libraries(lodestone_hnsw_bench PRIVATE lodestone)
target_include_directories(lodestone_hnsw_bench PRIVATE ${CMAKE_SOURCE_DIR}/src)

# D5 (phase 4.3): baselines are bench-only dependencies (ADR-001), built by
# scripts/baselines-setup.sh at pinned versions into LODESTONE_BASELINES_PREFIX.
if(LODESTONE_BUILD_BASELINES)
  add_executable(lodestone_ann_bench bench/ann_bench.cc)
  target_include_directories(lodestone_ann_bench SYSTEM PRIVATE ${LODESTONE_BASELINES_PREFIX}/include)
  target_include_directories(lodestone_ann_bench PRIVATE ${CMAKE_SOURCE_DIR}/src)
  # hnswlib picks its SIMD at compile time from these macros. AVX2+FMA matches
  # Lodestone's kernel (ADR-018) and FAISS's avx2 build; no AVX-512 for anyone.
  target_compile_options(lodestone_ann_bench PRIVATE -mavx2 -mfma -Wno-conversion -Wno-shadow -Wno-unused-parameter)
  target_link_libraries(lodestone_ann_bench PRIVATE lodestone)
  # FAISS needs OpenBLAS and OpenMP; without it the bench still compares hnswlib.
  find_library(FAISS_LIB faiss_avx2 PATHS ${LODESTONE_BASELINES_PREFIX}/lib NO_DEFAULT_PATH)
  if(FAISS_LIB)
    find_package(OpenMP REQUIRED)
    find_package(BLAS REQUIRED)
    find_package(LAPACK REQUIRED)
    target_compile_definitions(lodestone_ann_bench PRIVATE LODESTONE_HAVE_FAISS)
    target_link_libraries(lodestone_ann_bench PRIVATE ${FAISS_LIB} OpenMP::OpenMP_CXX ${LAPACK_LIBRARIES} ${BLAS_LIBRARIES})
    set_target_properties(lodestone_ann_bench PROPERTIES BUILD_RPATH ${LODESTONE_BASELINES_PREFIX}/lib)
  else()
    message(STATUS "FAISS not found: lodestone_ann_bench is built without the FAISS rows")
  endif()
endif()
