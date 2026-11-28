#ifndef RAXML_BOOTSTRAP_BOOTSTRAPGENERATOR_HPP_
#define RAXML_BOOTSTRAP_BOOTSTRAPGENERATOR_HPP_

#include "../PartitionedMSA.hpp"

struct BootstrapReplicate
{
  std::vector<doubleVector> fp_site_weights;
  WeightVectorList uint_site_weights;
  void convert_uint_to_fp();
  void convert_fp_to_uint();
  BootstrapReplicate() {}
};

typedef std::vector<BootstrapReplicate> BootstrapReplicateList;

typedef std::tuple<const PartitionedMSA&, const BootstrapReplicate&> BootstrapMSA;

class BootstrapGenerator
{
public:
  BootstrapGenerator ();
  virtual
  ~BootstrapGenerator ();

  BootstrapReplicate generate(const PartitionedMSA& parted_msa, unsigned long random_seed, bool bayesian);
  WeightVector generate(const MSA& msa, unsigned long random_seed);
  doubleVector generate_bayesian(const MSA& msa, unsigned long random_seed);

private:
  WeightVector generate(const MSA& msa, RandomGenerator& gen);
  doubleVector generate_bayesian(const MSA& msa, RandomGenerator& gen);
//  doubleVector generate(const MSA& msa, RandomGenerator& gen, bool bayesian);
  doubleVector dirichlet(unsigned int n_sites);
};

#endif /* RAXML_BOOTSTRAP_BOOTSTRAPGENERATOR_HPP_ */
