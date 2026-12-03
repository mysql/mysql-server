// Modified for the MySQL CMake integration; see README.mysql and Git history.
template <typename T, typename DatasetView, typename Lambdas,
          typename ResultElem, bool kShouldPrefetch,
          typename CallbackFunctor>
enable_if_t<std::is_same_v<T, float>, void>
DenseAccumulatingDistanceMeasureOneToManyInternal(
    const DatapointPtr<T>& query, const DatasetView* __restrict__ database,
    const Lambdas& lambdas, MutableSpan<ResultElem> result,
    CallbackFunctor* __restrict__ callback, ThreadPool* pool);
template <typename T, typename DatasetView, typename Lambdas,
          typename ResultElem, bool kShouldPrefetch,
          typename CallbackFunctor>
enable_if_t<std::is_same_v<T, double>, void>
DenseAccumulatingDistanceMeasureOneToManyInternal(
    const DatapointPtr<T>& query, const DatasetView* __restrict__ database,
    const Lambdas& lambdas, MutableSpan<ResultElem> result,
    CallbackFunctor* __restrict__ callback, ThreadPool* pool);
