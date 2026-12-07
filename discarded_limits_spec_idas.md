<!-- Copyright (c) 2026, Oracle and/or its affiliates. -->

# Discarded ANN limit designs

This document records alternatives considered during design. They are not part
of the current contract in [storage/innobase/vector/ivf_aux_table_tunables.md](storage/innobase/vector/ivf_aux_table_tunables.md).

## Boolean expansion controls

`vector_search_iterative_filtering` tied overfetch and continuation to SQL
filtering. A proposed replacement, `vector_search_auto_expand_probes`, would
have made expansion an independent ON/OFF choice.

The chosen control is `vector_search_max_expansion_postings`. Its zero value
already prevents expansion; positive values also express an allowance for
additional posting work. A separate boolean is unnecessary.

## A maximum number of lists

`vector_search_max_probes` was proposed as a ceiling on the total number of
lists searched. This provides a simple spatial bound, but list sizes can vary
substantially. Counting examined expansion postings better reflects additional
work. `vector_search_probes` still specifies the size of each group.

## Selectivity-based collector sizing

An earlier formula combined SQL LIMIT, a selectivity estimate, an own-change
allowance, a minimum-neighbor setting, and a factor of 1.5:

```text
H = min(N, max(vector_search_min_neighbors, K / selectivity * 1.5 + U))
```

There was no concrete selectivity-estimate producer to justify the factor or
validate its effect. Switching from an unknown estimate to a numeric estimate
could also reduce capacity and recall. The current filtered-scan rule is simply
`H = N`; `vector_search_min_neighbors` is not provided. Estimate-based sizing
can be reconsidered alongside a concrete estimator and measurements.

## A cumulative eligible-posting threshold

Another rule would stop expansion once the scan had cumulatively admitted or
considered `H` eligible postings across groups. That would stop even when no
group had discarded a candidate and SQL still needed survivors.

The chosen rule checks overflow for each completed group and separately checks
cumulative expansion work. Draining a group does not consume a scan-wide quota
of eligible candidates tied to `H`.
