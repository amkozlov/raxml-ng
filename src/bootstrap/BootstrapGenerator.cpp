#include "BootstrapGenerator.hpp"

void BootstrapReplicate::convert_uint_to_fp()
{
  fp_site_weights.clear();
  fp_site_weights.reserve(uint_site_weights.size());

  for (const WeightVector& int_weights: uint_site_weights)
  {
    doubleVector double_weights;
    double_weights.reserve(int_weights.size());
    for (WeightType w : int_weights)
      double_weights.emplace_back((double) w);
    fp_site_weights.emplace_back(double_weights);
  }
}

void BootstrapReplicate::convert_fp_to_uint()
{
  uint_site_weights.clear();
  uint_site_weights.reserve(fp_site_weights.size());

  for (const doubleVector& double_weights: fp_site_weights)
  {
    WeightVector int_weights;
    int_weights.reserve(double_weights.size());
    for (WeightType w : double_weights)
      int_weights.emplace_back((WeightType) round(w));
    uint_site_weights.emplace_back(int_weights);
  }
}

template<typename T>
static T compress_weights(unsigned int comp_len, const WeightVector& msa_weights,
                          const T& rep_weights)
{
  T result(comp_len, 0);

  assert(!msa_weights.empty());

  unsigned int pos = 0;
  for (unsigned int i = 0; i < comp_len; ++i)
  {
    for (unsigned int j = 0; j < msa_weights[i]; ++j)
      result[i] += rep_weights[pos++];
  }

  return result;
}


BootstrapGenerator::BootstrapGenerator ()
{
  // TODO Auto-generated constructor stub

}

BootstrapGenerator::~BootstrapGenerator ()
{
  // TODO Auto-generated destructor stub
}

BootstrapReplicate BootstrapGenerator::generate(const PartitionedMSA& parted_msa,
                                                unsigned long random_seed, bool bayesian)
{
  BootstrapReplicate result;

  RandomGenerator gen(random_seed);

  if (bayesian)
  {
    for (const auto& pinfo: parted_msa.part_list())
      result.fp_site_weights.emplace_back(generate_bayesian(pinfo.msa(), gen));
  }
  else
  {
    for (const auto& pinfo: parted_msa.part_list())
      result.uint_site_weights.emplace_back(generate(pinfo.msa(), gen));
  }

  return result;
}

WeightVector BootstrapGenerator::generate(const MSA& msa, unsigned long random_seed)
{
  RandomGenerator gen(random_seed);

  return generate(msa, gen);
}

doubleVector BootstrapGenerator::generate_bayesian(const MSA& msa, unsigned long random_seed)
{
  RandomGenerator gen(random_seed);

  return generate_bayesian(msa, gen);
}

WeightVector BootstrapGenerator::generate(const MSA& msa, RandomGenerator& gen)
{
  unsigned int orig_len = (unsigned int) msa.num_sites();
  unsigned int comp_len = (unsigned int) msa.length();

  WeightVector w_buf(orig_len, 0);

  std::uniform_int_distribution<unsigned int> distr(0, orig_len-1);

  for (unsigned int i = 0; i < orig_len; ++i)
  {
    auto site = distr(gen);
    w_buf[site]++;
  }

  if (orig_len == comp_len)
    return w_buf;
  else
    return compress_weights(comp_len, msa.weights(), w_buf);
}

doubleVector BootstrapGenerator::generate_bayesian(const MSA& msa, RandomGenerator& gen)
{
  unsigned int orig_len = (unsigned int) msa.num_sites();
  unsigned int comp_len = (unsigned int) msa.length();

  doubleVector w_buf = dirichlet(orig_len, gen);

  if (orig_len == comp_len)
    return w_buf;
  else
    return compress_weights(comp_len, msa.weights(), w_buf);
}

doubleVector BootstrapGenerator::dirichlet(unsigned int n_sites, RandomGenerator& gen)
{
  doubleVector weights(n_sites, 0.0);
  doubleVector intervals(n_sites + 1, 0.0);

  std::uniform_int_distribution<unsigned int> distr(1, RAND_MAX-1);

  assert(n_sites > 2);

  intervals[1] = 1.0;

  for(unsigned int i = 2; i < n_sites+1; i++){
    intervals[i] = (double)(distr(gen)) / RAND_MAX;
  }

  sort(intervals.begin(), intervals.end());

  for(unsigned int i = 1; i < n_sites+1; i++){
    weights[i-1] = n_sites * (intervals[i] - intervals[i-1]);
  }

  return weights;
}
