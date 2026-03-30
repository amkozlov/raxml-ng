#include "BootstrapGenerator.hpp"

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

  for (const auto& pinfo: parted_msa.part_list())
    result.site_weights.emplace_back(generate(pinfo.msa(), gen, bayesian));

  return result;
}

doubleVector BootstrapGenerator::generate(const MSA& msa, unsigned long random_seed, bool bayesian)
{
  RandomGenerator gen(random_seed);

  return generate(msa, gen, bayesian);
}

doubleVector BootstrapGenerator::generate(const MSA& msa, RandomGenerator& gen, bool bayesian)
{
  unsigned int orig_len = (unsigned int) msa.num_sites();
  unsigned int comp_len = (unsigned int) msa.length();


  doubleVector w_buf;
  if (bayesian) {
    w_buf = dirichlet(orig_len);
  }
  else
  {
    w_buf = doubleVector(orig_len, 0.0);

    std::uniform_int_distribution<unsigned int> distr(0, orig_len-1);

    for (unsigned int i = 0; i < orig_len; ++i)
    {
      auto site = distr(gen);
      w_buf[site] += 1.0;
    }
  }
  if (orig_len == comp_len)
    return w_buf;
  else
  {
    doubleVector result(comp_len, 0);
    auto orig_weights = msa.weights();

    assert(!orig_weights.empty());

    unsigned int pos = 0;
    for (unsigned int i = 0; i < comp_len; ++i)
    {
      for (unsigned int j = 0; j < orig_weights[i]; ++j)
        result[i] += w_buf[pos++];
    }

    return result;
  }
}



doubleVector BootstrapGenerator::dirichlet(unsigned int n_sites)
{
  doubleVector weights(n_sites, 0.0);
  doubleVector intervals(n_sites + 1, 0.0);

  assert(n_sites > 2);

  intervals[1] = 1.0;

  for(unsigned int i = 2; i < n_sites+1; i++){
    intervals[i] = (double)(rand()) / RAND_MAX;
  }

  sort(intervals.begin(), intervals.end());

  for(unsigned int i = 1; i < n_sites+1; i++){
    weights[i-1] = n_sites * (intervals[i] - intervals[i-1]);
  }

  return weights;
}
