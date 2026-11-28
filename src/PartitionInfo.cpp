#include "PartitionInfo.hpp"

#include "Options.hpp"

using namespace std;

PartitionInfo::~PartitionInfo ()
{
}

size_t PartitionInfo::length() const
{
  const auto& st = stats();
  return st.pattern_count ? st.pattern_count : st.site_count;
}

size_t PartitionInfo::taxon_clv_size(bool partial) const
{
  auto sites = partial ? (_msa.num_patterns() ? _msa.num_patterns() : _msa.num_sites()) : length();
  return _model.clv_entry_size() * sites;
}

size_t PartitionInfo::mark_partition_sites(unsigned int part_num, std::vector<unsigned int>& site_part) const
{
  size_t start, end, stride;
  size_t i;
  size_t sites_assigned = 0;
  const char * range = _range_string.c_str();

//  if (_range_string == "auto")
//  {
//    auto& col_entropies = stats().column_entropies;
//    printf("%lu %lu\n\n", site_part.size(), col_entropies.size());
//    for (i = 0; i < site_part.size(); ++i)
//    {
//      if (col_entropies[i] > 0.5 * part_num)
//        continue;
//      site_part[i] = part_num;
//      sites_assigned++;
//    }
//    return sites_assigned;
//  }

  do
  {
    while(*range == ',')
      range++;

    int read = 0;
    /* try to parse strided format first */
    read = sscanf(range, "%zu-%zu\\%zu", &start, &end, &stride);
    if (read != 3)
      read = sscanf(range, "%zu-%zu/%zu", &start, &end, &stride);
    if (read != 3)
    {
      /* try to parse contiguous range format first */
      stride = 1;
      read = sscanf(range, "%zu-%zu", &start, &end);
      if (read != 2)
      {
        /* finally, check if we have a single column */
        read = sscanf(range, "%zu", &start);
        end = start;
      }
    }
    if (read && start >= 1 && end <= site_part.size() && start <= end)
    {
      /* remember indices are 1-based in the partition file! */
      for (i = start-1; i <= end-1; ++i)
      {
        if ((i - start + 1) % stride == 0)
        {
          if (!site_part[i])
          {
            site_part[i] = part_num;
            sites_assigned++;
          }
          else
            throw MultiplePartitionForSiteException(*this, i+1);
        }
      }
    }
    else
      throw InvalidPartitionRangeException(*this);
  }
  while ((range = strchr(range, ',')) != NULL);

  return sites_assigned;
}

void PartitionInfo::compress_patterns(bool store_backmap)
{
  _msa.compress_patterns(model().charmap(), store_backmap);
}

void PartitionInfo::set_id_weights()
{
  _msa.set_id_weights();
}

corax_msa_stats_t * PartitionInfo::compute_stats(unsigned long stats_mask) const
{
  const unsigned int * weights = _msa.weights().empty() ? nullptr : _msa.weights().data();
  corax_msa_stats_t * stats = corax_msa_compute_stats(_msa.pll_msa(), _model.num_states(),
                                                        _model.charmap(), weights, stats_mask);

  coraxlib_check_error("ERROR computing MSA stats");
  assert(stats);

  if ((stats_mask & CORAX_MSA_STATS_FREQS) &&_msa.probabilistic() &&
      _model.param_mode(CORAX_OPT_PARAM_FREQUENCIES) == ParamValue::empirical)
  {
    assert(stats->states == _msa.states());
    assert(stats->freqs);

    auto freqs = _msa.state_freqs();
    memcpy(stats->freqs, freqs.data(), _msa.states() * sizeof(double));
  }

  return stats;
}

const PartitionStats& PartitionInfo::stats() const
{
  if (_stats.empty() && !_msa.empty())
  {
    unsigned long stats_mask = CORAX_MSA_STATS_GAP_PROP;
    stats_mask |= CORAX_MSA_STATS_FREQS;
    stats_mask |= CORAX_MSA_STATS_INV_PROP;
    stats_mask |= CORAX_MSA_STATS_GAP_SEQS;

    stats_mask |= CORAX_MSA_STATS_ENTROPY;

    if (_model.param_mode(CORAX_OPT_PARAM_SUBST_RATES) == ParamValue::empirical)
      stats_mask |= CORAX_MSA_STATS_SUBST_RATES;

    auto pll_stats = compute_stats(stats_mask);
    auto states = _model.num_states();

    _stats.site_count = _msa.num_sites();
    _stats.pattern_count = _msa.num_patterns();
    _stats.inv_prop = pll_stats->inv_prop;

    _stats.gap_prop = pll_stats->gap_prop;
    _stats.gap_seqs.assign(pll_stats->gap_seqs, pll_stats->gap_seqs + pll_stats->gap_seqs_count);

    _stats.emp_base_freqs.assign(pll_stats->freqs, pll_stats->freqs + states);
    if (pll_stats->subst_rates)
    {
      _stats.emp_subst_rates.assign(pll_stats->subst_rates,
                                    pll_stats->subst_rates + CORAX_SUBST_RATE_COUNT(states));
    }

    _stats.mean_column_entropy = pll_stats->entropy;
//    if (pll_stats->column_entropies)
//    {
//      _stats.column_entropies.assign(pll_stats->column_entropies, pll_stats->column_entropies + _stats.site_count);
////      printf("Site entropy: ");
////      for (size_t i = 0; i < _stats.site_count; ++i)
////        printf("%.3f ", pll_stats->column_entropies[i]);
////      printf("\n\n");
//    }

    corax_msa_destroy_stats(pll_stats);
  }

  return _stats;
};

void PartitionInfo::set_model_empirical_params()
{
  assign(_model, stats());
}

void assign(Model& model, const PartitionStats& stats)
{
  /* either compute empirical P-inv, or set the fixed user-specified value */
  switch (model.param_mode(CORAX_OPT_PARAM_PINV))
  {
    case ParamValue::empirical:
      model.pinv(stats.inv_prop);
      break;
    case ParamValue::ML:
      /* use half of empirical pinv as a starting value */
      model.pinv(stats.inv_prop / 2);
      break;
    case ParamValue::user:
    case ParamValue::undefined:
      /* nothing to do here */
      break;
    default:
      assert(0);
  }

   /* assign empirical base frequencies */
  switch (model.param_mode(CORAX_OPT_PARAM_FREQUENCIES))
  {
    case ParamValue::empirical:
      assert(stats.emp_base_freqs.size() == model.num_states());
      model.base_freqs(stats.emp_base_freqs);
      break;
    case ParamValue::user:
    case ParamValue::equal:
    case ParamValue::ML:
    case ParamValue::model:
      /* nothing to do here */
      break;
    default:
      assert(0);
  }

  /* assign empirical substitution rates */
  switch (model.param_mode(CORAX_OPT_PARAM_SUBST_RATES))
  {
    case ParamValue::empirical:
    {
      assert(stats.emp_subst_rates.size() == CORAX_SUBST_RATE_COUNT(model.num_states()));
      model.subst_rates(stats.emp_subst_rates);
      break;
    }
    case ParamValue::equal:
    case ParamValue::user:
    case ParamValue::ML:
    case ParamValue::model:
      /* nothing to do here */
      break;
    default:
      assert(0);
  }
}


InvalidPartitionRangeException::InvalidPartitionRangeException(const PartitionInfo& pinfo) :
  RaxmlException("")
{
  _message = format_message("Invalid range in partition %s: %s",
                            pinfo.name().c_str(), pinfo.range_string().c_str());
}


MultiplePartitionForSiteException::MultiplePartitionForSiteException(const PartitionInfo& pinfo1, size_t site) :
  RaxmlException(""), _site(site), part1_name(pinfo1.name())
{}

void MultiplePartitionForSiteException::update_message() const
{
  _message = format_message("Alignment site %u assigned to multiple partitions: "
      "\"%s\" and \"%s\"!", _site, part1_name.c_str(), part2_name.c_str());
}


MissingPartitionForSiteException::MissingPartitionForSiteException() : RaxmlException("")
{ }

void MissingPartitionForSiteException::update_message() const
{
  std::stringstream ss;
  ss << "Found " << _unassigned_sites.size() <<
      " alignment site(s) which are not assigned to any partition:" << std::endl;
  for (auto s: _unassigned_sites)
    ss << s << " ";

  ss << std::endl << "Please fix your data!";
  _message = ss.str();
}
