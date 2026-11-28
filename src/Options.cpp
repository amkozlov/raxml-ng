#include "Options.hpp"
#include "ModelConstants.hpp"
#include "corax/model/gamma.h"
#include "modeltest/ModelDefinitions.hpp"
#include "modeltest/RHASHeuristic.hpp"
#include "types.hpp"
//#include <stdlib.h>
#include <climits>

using namespace std;

static SupportMetricSet BS_METRICS_WITH_ML_TREES   { BranchSupportMetric::fbp, BranchSupportMetric::rbs,
                                                     BranchSupportMetric::tbe, BranchSupportMetric::tcf,
                                                     BranchSupportMetric::ic1, BranchSupportMetric::ica};

static SupportMetricSet BS_METRICS_WITH_PB_TREES   { BranchSupportMetric::fbp, BranchSupportMetric::rbs,
                                                     BranchSupportMetric::tbe, BranchSupportMetric::ebg,
                                                     BranchSupportMetric::pbs, BranchSupportMetric::tcf,
                                                     BranchSupportMetric::ic1, BranchSupportMetric::ica};

static SupportMetricSet BS_METRICS_WITH_PARS_TREES { BranchSupportMetric::ps };

static SupportMetricSet BS_METRICS_WITH_MSA_REPS   { BranchSupportMetric::fbp, BranchSupportMetric::rbs,
                                                     BranchSupportMetric::tbe, BranchSupportMetric::ebg,
                                                     BranchSupportMetric::pbs, BranchSupportMetric::sh_alrt,
                                                     BranchSupportMetric::tcf,
                                                     BranchSupportMetric::ic1, BranchSupportMetric::ica };

Options::Options() : opt_version(RAXML_OPT_VERSION), cmdline(""), command(Command::none),
use_tip_inner(true), use_pattern_compression(true), use_prob_msa(false), use_rate_scalers(false),
use_repeats(true), use_rba_partload(true), use_energy_monitor(true), use_old_constraint(false),
use_spr_fastclv(true), use_bs_pars(true), use_par_pars(true), use_pythia(true), use_tree_streaming(false),
use_pars_spr(false),
optimize_model(true), optimize_brlen(true), topology_opt_method(TopologyOptMethod::adaptive),
stopping_rule(StoppingRule::none), force_mode(false), safety_checks(SafetyCheck::all),
redo_mode(false), nofiles_mode(false), write_interim_results(true), write_bs_msa(false),
allgap_seqs_action(AbnormalSequenceAction::error), dup_seqs_action(AbnormalSequenceAction::keep),
log_level(LogLevel::progress), msa_format(FileFormat::autodetect), data_type(DataType::autodetect),
random_seed(0), start_trees(), lh_epsilon(DEF_LH_EPSILON), lh_epsilon_brlen_triplet(DEF_LH_EPSILON_BRLEN_TRIPLET),
spr_radius(-1), spr_cutoff(1.0),
brlen_linkage(CORAX_BRLEN_SCALED), brlen_opt_method(CORAX_OPT_BLO_NEWTON_FAST),
brlen_min(RAXML_BRLEN_MIN), brlen_max(RAXML_BRLEN_MAX), brlen_reset_usertree(false), use_pars_brlen(true),
override_gamma_mode(), num_searches(1), terrace_maxsize(100),
num_bootstraps(1000), bootstop_criterion(BootstopCriterion::none), bootstop_cutoff(RAXML_BOOTSTOP_CUTOFF),
bootstop_interval(RAXML_BOOTSTOP_INTERVAL), bootstop_permutations(RAXML_BOOTSTOP_PERMUTES), bayesian_bootstrap(false),
tbe_naive(false), consense_cutoff(ConsenseCutoff::MR), tree_file(""), constraint_tree_file(""),
msa_file(""), model_file(""), weights_file(""), outfile_prefix(""),
num_threads(1), num_threads_max(1), num_ranks(1), num_workers(1), num_workers_max(UINT_MAX),
simd_arch(CORAX_ATTRIB_ARCH_CPU), thread_pinning(false), load_balance_method(LoadBalancing::benoit),
diff_pred_pars_trees(RAXML_CPYTHIA_TREES_NUM), nni_tolerance(1.0), nni_epsilon(10),
num_sh_reps(RAXML_SH_ALRT_REPS), sh_epsilon(RAXML_SH_ALRT_EPSILON), num_au_reps(RAXML_AU_REPS), au_cutoff(RAXML_AU_CUTOFF),
free_rate_min_categories(2), free_rate_max_categories(10), free_rate_opt_method(FreerateOptMethod::AUTO),
model_selection_criterion(InformationCriterion::bic), modeltest_heuristics({HeuristicType::FREERATE, HeuristicType::RHAS}),
modeltest_significant_ic_delta(10.0), modeltest_rhas(default_rate_heterogeneity_selection),
modeltest_gamma_modes(GammaModes::all()), modeltest_rhas_heuristic_mode(RHASHeuristicMode::AllSignficantCategoryCounts)
{
#ifdef _RAXML_JSON
  modeltest_json_output = true;
#else
  modeltest_json_output = false;
#endif
}

unsigned int Options::max_num_replicates(const SupportMetricSet& mset) const
{
  unsigned int num = 0;
  for (auto& m: bs_replicate_counts)
  {
    if (mset.count(m.first))
      num = std::max(num, m.second);
  }
  return num;
}

unsigned int Options::num_bootstrap_ml_trees() const
{
  return max_num_replicates(BS_METRICS_WITH_ML_TREES);
}

unsigned int Options::num_bootstrap_pars_trees() const
{
  return max_num_replicates(BS_METRICS_WITH_PB_TREES);
}

unsigned int Options::num_pars_trees() const
{
  return max_num_replicates(BS_METRICS_WITH_PARS_TREES);
}

unsigned int Options::num_bootstrap_msa_reps() const
{
  return max_num_replicates(BS_METRICS_WITH_MSA_REPS);
}

string Options::output_fname(const string& suffix) const
{
  if (nofiles_mode)
    return "";
  else
    return (outfile_prefix.empty() ? msa_file : outfile_prefix) + ".raxml." + suffix;
}

void Options::set_default_outfile(std::string& fname, const std::string& suffix)
{
  if (fname.empty())
    fname = output_fname(suffix);
}

void Options::set_default_outfiles()
{
  set_default_outfile(outfile_names.log, "log");
  set_default_outfile(outfile_names.checkpoint, "ckp");
  set_default_outfile(outfile_names.start_tree, "startTree");
  set_default_outfile(outfile_names.best_tree, "bestTree");
  set_default_outfile(outfile_names.best_tree_collapsed, "bestTreeCollapsed");
  set_default_outfile(outfile_names.best_model, "bestModel");
  set_default_outfile(outfile_names.partition_trees, "bestPartitionTrees");
  set_default_outfile(outfile_names.ml_trees, "mlTrees");
  set_default_outfile(outfile_names.bootstrap_trees, "bootstraps");
  set_default_outfile(outfile_names.support_tree, "support");
  set_default_outfile(outfile_names.fbp_support_tree, "supportFBP");
  set_default_outfile(outfile_names.rbs_support_tree, "supportRBS");
  set_default_outfile(outfile_names.tbe_support_tree, "supportTBE");
  set_default_outfile(outfile_names.ebg_support_tree, "supportEBG");
  set_default_outfile(outfile_names.ps_support_tree, "supportPS");
  set_default_outfile(outfile_names.pbs_support_tree, "supportPBS");
  set_default_outfile(outfile_names.sh_support_tree, "supportSH");
  set_default_outfile(outfile_names.ic1_support_tree, "supportIC1");
  set_default_outfile(outfile_names.ica_support_tree, "supportICA");
  set_default_outfile(outfile_names.tcf_support_tree, "supportTCF");
  set_default_outfile(outfile_names.terrace, "terrace");
  set_default_outfile(outfile_names.binary_msa, "rba");
  set_default_outfile(outfile_names.bootstrap_msa, "bootstrapMSA");
  set_default_outfile(outfile_names.rfdist, "rfDistances");
  set_default_outfile(outfile_names.cons_tree, "consensusTree");
  set_default_outfile(outfile_names.asr_tree, "ancestralTree");
  set_default_outfile(outfile_names.asr_probs, "ancestralProbs");
  set_default_outfile(outfile_names.asr_states, "ancestralStates");
  set_default_outfile(outfile_names.mut_map_tree, "mutationMapTree");
  set_default_outfile(outfile_names.mut_map_list, "mutationMapList");
  set_default_outfile(outfile_names.site_loglh, "siteLH");
  set_default_outfile(outfile_names.stat_tests, "statTests");
  set_default_outfile(outfile_names.plausible_trees, "plausibleTrees");
  set_default_outfile(outfile_names.modeltest_best_model, "moose.bestModel");
  if (modeltest_json_output)
    set_default_outfile(outfile_names.modeltest_json, "moose.json");
  else
    set_default_outfile(outfile_names.modeltest_xml, "moose.xml");
  set_default_outfile(outfile_names.tmp_best_tree, "lastTree.TMP");
  set_default_outfile(outfile_names.tmp_ml_trees, "mlTrees.TMP");
  set_default_outfile(outfile_names.tmp_bs_trees, "bootstraps.TMP");
}

std::string Options::checkp_file() const
{
//  if (num_workers != 1 && ParallelContext::num_ranks() > 1)
  if (coarse() && ParallelContext::num_ranks() > 1)
    return outfile_names.checkpoint + "." + to_string(ParallelContext::rank_id());
  else
    return outfile_names.checkpoint;
}


const std::string& Options::support_tree_file(BranchSupportMetric bsm) const
{
  if (bs_metrics.size() < 2 && bsm == BranchSupportMetric::fbp)
    return outfile_names.support_tree;
  else
  {
    if (bsm == BranchSupportMetric::fbp)
      return outfile_names.fbp_support_tree;
    else if (bsm == BranchSupportMetric::rbs)
      return outfile_names.rbs_support_tree;
    else if (bsm == BranchSupportMetric::tbe)
      return outfile_names.tbe_support_tree;
    else if (bsm == BranchSupportMetric::ebg)
      return outfile_names.ebg_support_tree;
    else if (bsm == BranchSupportMetric::ps)
      return outfile_names.ps_support_tree;
    else if (bsm == BranchSupportMetric::pbs)
      return outfile_names.pbs_support_tree;
    else if (bsm == BranchSupportMetric::sh_alrt)
      return outfile_names.sh_support_tree;
    else if (bsm == BranchSupportMetric::ic1)
      return outfile_names.ic1_support_tree;
    else if (bsm == BranchSupportMetric::ica)
      return outfile_names.ica_support_tree;
    else if (bsm == BranchSupportMetric::tcf)
      return outfile_names.tcf_support_tree;
    else
      return outfile_names.support_tree;
  }
}

std::string Options::bootstrap_msa_file(size_t bsnum) const
{
  return outfile_names.bootstrap_msa.empty() ? "" :
             outfile_names.bootstrap_msa + "." + to_string(bsnum) + ".phy";
}

std::string Options::bootstrap_partition_file() const
{
  return outfile_names.bootstrap_msa.empty() ? "" :
             outfile_names.bootstrap_msa + ".partition";
}

const std::string& Options::modeltest_results_file() const
{
  return modeltest_json_output ? outfile_names.modeltest_json : outfile_names.modeltest_xml;
}

bool Options::result_files_exist() const
{
  if (nofiles_mode)
    return false;

  switch (command)
  {
    case Command::evaluate:
    case Command::search:
      return sysutil_file_exists(best_tree_file()) || sysutil_file_exists(best_tree_collapsed_file()) ||
             sysutil_file_exists(best_model_file()) ||sysutil_file_exists(partition_trees_file());
    case Command::bootstrap:
      return sysutil_file_exists(bootstrap_trees_file()) ||
             (!tree_file.empty() && sysutil_file_exists(support_tree_file()));
    case Command::all:
      return sysutil_file_exists(best_tree_file()) || sysutil_file_exists(bootstrap_trees_file()) ||
             sysutil_file_exists(support_tree_file()) || sysutil_file_exists(best_model_file()) ||
             sysutil_file_exists(partition_trees_file()) || sysutil_file_exists(best_tree_collapsed_file());
    case Command::support:
      return sysutil_file_exists(support_tree_file());
    case Command::terrace:
      return sysutil_file_exists(terrace_file());
    case Command::start:
      return sysutil_file_exists(start_tree_file());
    case Command::bsmsa:
      return sysutil_file_exists(bootstrap_msa_file(1)) ||
             sysutil_file_exists(bootstrap_partition_file());
    case Command::rfdist:
      return sysutil_file_exists(rfdist_file());
    case Command::consense:
      return sysutil_file_exists(cons_tree_file());
    case Command::ancestral:
      return sysutil_file_exists(asr_tree_file()) || sysutil_file_exists(asr_probs_file()) ||
             sysutil_file_exists(asr_states_file());
    case Command::mutmap:
      return sysutil_file_exists(mut_maplist_file()) || sysutil_file_exists(mut_maptree_file());
    case Command::sitelh:
      return sysutil_file_exists(sitelh_file());
    case Command::modeltest:
      return sysutil_file_exists(modeltest_best_model_file());
    case Command::autest:
      return sysutil_file_exists(stat_tests_file()) || sysutil_file_exists(plausible_trees_file());
    default:
      return false;
  }
}

void Options::remove_result_files() const
{
  if (command == Command::search || command == Command::all || command == Command::evaluate)
  {
    sysutil_file_remove(best_tree_file());
    sysutil_file_remove(best_tree_collapsed_file());
    sysutil_file_remove(best_model_file());
    sysutil_file_remove(partition_trees_file());
    sysutil_file_remove(ml_trees_file());
  }

  if (command == Command::bootstrap || command == Command::all)
    sysutil_file_remove(bootstrap_trees_file());

  if (command == Command::support || command == Command::all ||
      (command == Command::bootstrap && !tree_file.empty()))
    sysutil_file_remove(support_tree_file());

  if (command == Command::terrace)
    sysutil_file_remove(terrace_file());

  if (command == Command::start)
    sysutil_file_remove(start_tree_file());

  if (command == Command::bsmsa)
  {
    size_t bsnum = 1;
    while (sysutil_file_exists(bootstrap_msa_file(bsnum)))
    {
      std::remove(bootstrap_msa_file(bsnum).c_str());
      bsnum++;
    }
    sysutil_file_remove(bootstrap_partition_file());
  }

  if (command == Command::rfdist)
    sysutil_file_remove(rfdist_file());

  if (command == Command::consense)
    sysutil_file_remove(cons_tree_file());

  if (command == Command::sitelh)
    sysutil_file_remove(sitelh_file());

  if (command == Command::ancestral)
  {
    sysutil_file_remove(asr_tree_file());
    sysutil_file_remove(asr_probs_file());
    sysutil_file_remove(asr_states_file());
  }

  if (command == Command::mutmap)
  {
    sysutil_file_remove(mut_maplist_file());
    sysutil_file_remove(mut_maptree_file());
  }

  if (command == Command::modeltest)
  {
    sysutil_file_remove(modeltest_json_file());
    sysutil_file_remove(modeltest_xml_file());
    sysutil_file_remove(modeltest_best_model_file());
  }

  if (command == Command::autest)
  {
    sysutil_file_remove(stat_tests_file());
    sysutil_file_remove(plausible_trees_file());
  }
}

void Options::remove_tmp_files() const
{
  sysutil_file_remove(tmp_best_tree_file());
  sysutil_file_remove(tmp_ml_trees_file());
  sysutil_file_remove(tmp_bs_trees_file());
}

string Options::free_rate_opt_method_name() const
{
    switch(free_rate_opt_method)
    {
    case FreerateOptMethod::AUTO:
        return "AUTO";
    case FreerateOptMethod::EM_BFGS:
        return "weights: Expectation-Maximization, rates: L-BFGS-B";
    case FreerateOptMethod::EM_BRENT:
        return "weights: Expectation-Maximization, rates: Brent";
    case FreerateOptMethod::LBFGSB:
        return "weights: L-BFGS-B, rates: L-BFGS-B";
    default:
        return "UNKNOWN";
    }
}

string Options::free_rate_opt_method_short_name() const
{
    switch(free_rate_opt_method)
    {
    case FreerateOptMethod::AUTO:
        return "AUTO";
    case FreerateOptMethod::EM_BFGS:
        return "EM-BFGS";
    case FreerateOptMethod::EM_BRENT:
        return "EM-BRENT";
    case FreerateOptMethod::LBFGSB:
        return "BFGS-BFGS";
    default:
        return "UNKNOWN";
    }
}

std::string Options::ic_name() const
{
    switch (model_selection_criterion)
    {
        case InformationCriterion::aic:
            return "AIC";
        case InformationCriterion::aicc:
            return "AICc";
        case InformationCriterion::bic:
            return "BIC";
        default:
            assert(0);
            return "UNKNOWN";
    }
}

string Options::simd_arch_name() const
{
  switch(simd_arch)
  {
    case CORAX_ATTRIB_ARCH_CPU:
#ifdef HAVE_AUTOVEC
      return "NATIVE (autovec)";
#else
      return "NONE (scalar)";
#endif
    case CORAX_ATTRIB_ARCH_SSE:
      return "SSE3";
    case CORAX_ATTRIB_ARCH_AVX:
      return "AVX";
    case CORAX_ATTRIB_ARCH_AVX2:
      return "AVX2";
    case CORAX_ATTRIB_ARCH_AVX512:
      return "AVX512";
    default:
      return "UNKNOWN";
  }
}

string Options::consense_type_name() const
{
  switch(consense_cutoff)
  {
    case 0:
      return "MRE";
    case 50:
      return "MR";
    case 100:
      return "STRICT";
    default:
      return "MR" + to_string(consense_cutoff);
  }
}

string Options::stopping_rule_name() const
{
  switch (stopping_rule)
  {
    case StoppingRule::none:
      return  "OFF";
    case StoppingRule::sn_rell:
      return  "Sampling Noise RELL";
    case StoppingRule::sn_normal:
      return "Sampling Noise Normal";
    case StoppingRule::kh:
      return "KH";
    case StoppingRule::kh_mult:
      return "KH - multiple testing correction";
    default:
      assert(0);
      return "UNKNOWN";
  }
}

std::ostream& operator<<(std::ostream& stream, const Options& opts)
{
  stream << "RAxML-NG was called at " << sysutil_fmt_time(global_timer().start_time())
         << " as follows:" << endl << endl << opts.cmdline << endl << endl;

  stream << "Analysis options:" << endl;

  stream << "  run mode: ";
  if (opts.auto_model() && opts.command != Command::modeltest &&
      opts.command != Command::check && opts.command != Command::start &&
      opts.command != Command::bsmsa && opts.command != Command::pythia)
  {
    stream << "Model selection + ";
  }
  switch(opts.command)
  {
    case Command::search:
      stream << "ML tree search";
      break;
    case Command::evaluate:
      stream << "Evaluate tree likelihood";
      break;
    case Command::bootstrap:
      stream << "Bootstrapping";
      break;
    case Command::all:
      stream << "Tree with branch support";
      break;
    case Command::support:
      stream << "Compute bipartition support";
      break;
    case Command::bsconverge:
      stream << "A posteriori bootstrap convergence test";
      break;
    case Command::bsmsa:
      stream << "Generate bootstrap replicate MSAs";
      break;
    case Command::terrace:
      stream << "Count/enumerate trees on a phylogenetic terrace";
      break;
    case Command::check:
      stream << "Alignment validation";
      break;
    case Command::parse:
      stream << "Alignment parsing and compression";
      break;
    case Command::start:
      stream << "Starting tree generation";
      break;
    case Command::rfdist:
      stream << "RF distance computation";
      break;
    case Command::consense:
      stream << "Build consensus tree";
      break;
    case Command::ancestral:
      stream << "Ancestral state reconstruction";
      break;
    case Command::mutmap:
      stream << "Mutation mapping";
      break;
    case Command::sitelh:
      stream << "Per-site likelihood computation";
      break;
    case Command::pythia:
      stream << "Phylogenetic difficulty prediction";
      break;
    case Command::modeltest:
      stream << "Model selection";
      break;
    case Command::autest:
      stream << "AU test";
      break;
    default:
      break;
  }

  if ((opts.command == Command::search || opts.command == Command::bootstrap ||
      opts.command == Command::all) &&
      opts.topology_opt_method != TopologyOptMethod::none)
  {
    stream << " (";
    switch (opts.topology_opt_method)
    {
      case TopologyOptMethod::classic:
        stream << "classic";
        break;
      case TopologyOptMethod::adaptive:
        stream << "adaptive";
        break;
      case TopologyOptMethod::rapidBS:
         stream << "rapid bootstrap";
         break;
      case TopologyOptMethod::nniRound:
        stream << "NNI round";
        break;
      case TopologyOptMethod::simplified:
        stream << "simplified";
        break;
      case TopologyOptMethod::adafast:
        stream << "fast adaptive";
        break;
      case TopologyOptMethod::none:
        stream << "OFF";
        break;
    }
    stream << ")";
  }

  if (opts.command == Command::bootstrap || opts.command == Command::all ||
      opts.command == Command::support)
  {
    stream << " (";
    for (auto it = opts.bs_metrics.cbegin(); it != opts.bs_metrics.cend(); ++it)
    {
      if (it != opts.bs_metrics.cbegin())
        stream << " + ";

      switch (*it)
      {
        case BranchSupportMetric::fbp:
          stream << "Felsenstein Bootstrap";
          break;
        case BranchSupportMetric::rbs:
          stream << "Rapid Bootstrap";
          break;
        case BranchSupportMetric::tbe:
          stream << "Transfer Bootstrap";
          break;
        case BranchSupportMetric::ebg:
          stream << "Educated Bootstrap Guesser";
          break;
        case BranchSupportMetric::sh_alrt:
          stream << "SH-aLRT";
          break;
        case BranchSupportMetric::ps:
          stream << "Parsimony Support";
          break;
        case BranchSupportMetric::pbs:
          stream << "Parsimony Bootstrap";
          break;
        case BranchSupportMetric::ic1:
          stream << "Internode Certainty";
          break;
        case BranchSupportMetric::ica:
          stream << "Internode Certainty All";
          break;
        case BranchSupportMetric::tcf:
          stream << "Tree Concordance Factor";
          break;
      }
    }
    stream << ")";

    if (opts.bayesian_bootstrap)
      stream << " (Bayesian bootstrapping)";
  }

  if (opts.command == Command::consense)
  {
    stream << " (" << opts.consense_type_name() << ")";
  }

  if (opts.command == Command::autest)
  {
    stream << " (replicates: " << opts.num_au_reps << ", cutoff: " << opts.au_cutoff << ")";
  }

  /* end of run mode line */
  stream << endl;

  stream << "  start tree(s): ";
  for (auto it = opts.start_trees.cbegin(); it != opts.start_trees.cend(); ++it)
  {
    if (it != opts.start_trees.cbegin())
      stream << " + ";

    switch(it->first)
    {
      case StartingTree::random:
        stream << "random" << " (" << it->second << ")";
        break;
      case StartingTree::parsimony:
        stream << "parsimony" << (opts.use_pars_spr ? "+SPR" : "") << (opts.use_pars_brlen ? "+BRLEN" : "")
               << " (" << it->second << ")";
        break;
      case StartingTree::user:
        stream << "user";
        break;
      case StartingTree::adaptive:
        stream << "adaptive";
        break;
      case StartingTree::consensus:
        stream << "consensus (cutoff: " << opts.consense_cutoff << "%)";
        break;
    }
  }
  stream << endl;

  auto num_bootstraps = opts.command != Command::bootstrap ? opts.num_bootstraps :
                        opts.bs_replicate_counts.at(*opts.bs_metrics.begin());
  if ((opts.command == Command::bootstrap || opts.command == Command::all ||
      opts.command == Command::bsmsa) && num_bootstraps > 0)
  {
    stream << "  bootstrap replicates: ";
    stream << (opts.use_bs_pars ? "parsimony (" : "random (");
    if (opts.bootstop_criterion == BootstopCriterion::none)
      stream << num_bootstraps << ")";
    else
    {
      stream << "max: " << num_bootstraps << ") + bootstopping (";
      switch(opts.bootstop_criterion)
      {
        case BootstopCriterion::autoFC:
          stream << "autoFC";
          break;
        case BootstopCriterion::autoMR:
          stream << "autoMR";
          break;
        case BootstopCriterion::autoMRE:
          stream << "autoMRE";
          break;
        default:
          assert(0);
      }
      stream << ", cutoff: " << opts.bootstop_cutoff << ")";
    }
    stream << endl;
  }

  if (!opts.constraint_tree_file.empty())
  {
    stream << "  topological constraint: " << opts.constraint_tree_file;
    stream <<  " (algorithm: " << (opts.use_old_constraint ? "OLD" : "NEW") << ")";
    stream << endl;
  }

  if (!opts.weights_file.empty())
    stream << "  site weights: " << opts.weights_file << endl;

  if (!opts.outgroup_taxa.empty())
  {
    stream << "  outgroup taxa: ";
    for (auto it = opts.outgroup_taxa.cbegin(); it != opts.outgroup_taxa.cend(); ++it)
    {
      if (it != opts.outgroup_taxa.cbegin())
        stream << ",";
      stream << *it;
    }
    stream << endl;
  }

  stream << "  random seed: " << opts.random_seed << endl;

  if (opts.command == Command::bootstrap || opts.command == Command::all ||
      opts.command == Command::search || opts.command == Command::evaluate ||
      opts.command == Command::parse || opts.command == Command::ancestral ||
      opts.command == Command::modeltest)
  {
    stream << "  tip-inner: " << (opts.use_tip_inner ? "ON" : "OFF") << endl;
    stream << "  pattern compression: " << (opts.use_pattern_compression ? "ON" : "OFF") << endl;
    stream << "  per-rate scalers: " << (opts.use_rate_scalers ? "ON" : "OFF") << endl;
    stream << "  site repeats: " << (opts.use_repeats ? "ON" : "OFF") << endl;

    stream << "  logLH epsilon: " ;
    stream << "general: " << opts.lh_epsilon << ", ";
    stream << "brlen-triplet: " << opts.lh_epsilon_brlen_triplet;
    stream << endl;

    if (opts.command == Command::search ||  opts.command == Command::all ||
        opts.command == Command::bootstrap)
    {
      stream << "  stopping rule: " << opts.stopping_rule_name() << endl;

      if (opts.spr_radius > 0)
        stream << "  fast spr radius: " << opts.spr_radius << endl;
      else
        stream << "  fast spr radius: AUTO" << endl;

      if (opts.spr_cutoff > 0.)
        stream << "  spr subtree cutoff: " << opts.spr_cutoff << endl;
      else
        stream << "  spr subtree cutoff: OFF" << endl;

      stream << "  fast CLV updates: " << (opts.use_spr_fastclv ? "ON" : "OFF") << endl;
    }

    stream << "  branch lengths: ";
    if (opts.brlen_linkage == CORAX_BRLEN_SCALED)
      stream << "proportional";
    else if (opts.brlen_linkage == CORAX_BRLEN_UNLINKED)
      stream << "unlinked";
    else
      stream << "linked";

    stream << " (";

    if (opts.optimize_brlen)
    {
      stream << "ML estimate, algorithm: ";
      switch(opts.brlen_opt_method)
      {
        case CORAX_OPT_BLO_NEWTON_FAST:
          stream << "NR-FAST";
          break;
        case CORAX_OPT_BLO_NEWTON_SAFE:
          stream << "NR-SAFE";
          break;
        case CORAX_OPT_BLO_NEWTON_GLOBAL:
          stream << "NR-GLOBAL";
          break;
        case CORAX_OPT_BLO_NEWTON_OLDFAST:
          stream << "legacy NR-FAST";
          break;
        case CORAX_OPT_BLO_NEWTON_OLDSAFE:
          stream << "legacy NR-SAFE";
          break;
      }
    }
    else
      stream << "user-specified";
    stream << ")" << endl;

    stream << "  FreeRate optimization method: " << opts.free_rate_opt_method_name() << endl;
  }

  if (opts.auto_model())
  {
    stream << "  model selection information criterion: " << opts.ic_name() << endl;
    stream << "  model selection heuristics: ";

    for (const auto &heuristic : opts.modeltest_heuristics)
    {
      switch(heuristic)
      {

        case HeuristicType::FREERATE:
          stream << "FreeRate "; break;
        case HeuristicType::RHAS:
          stream << "RHAS(ic-delta=" << opts.modeltest_significant_ic_delta
              << ", mode=" << (opts.modeltest_rhas_heuristic_mode == RHASHeuristicMode::AllSignficantCategoryCounts ? "all significant" : "only optimal")
              << ") ";
          break;
        default:
          break;
      }
    }
    if (opts.modeltest_heuristics.empty())
    {
      stream << " none";
    }
    stream << endl;

    if (!opts.modeltest_subst_models.empty())
    {
      stream << "  model selection substitution models: ";
      for (const auto &m : opts.modeltest_subst_models)
      {
        stream << m << " ";
      }
      stream << endl;
    }

    stream << "  model selection RHAS: ";
    for (const auto &r : opts.modeltest_rhas)
    {
      const auto &label = rate_heterogeneity_label.at(static_cast<size_t>(r));
      stream << (label.empty() ? "E" : label) << " ";
    }
    if (opts.modeltest_rhas.count(RateHeterogeneityType::FREE_RATE) ||
        opts.modeltest_rhas.count(RateHeterogeneityType::INVARIANT_FREE_RATE))
    {
      stream << " (FreeRate categories: " << opts.free_rate_min_categories << "-"
             << opts.free_rate_max_categories << ")";
    }
    stream << endl;
  }

  stream << "  SIMD kernels: " << opts.simd_arch_name() << endl;

  stream << "  parallelization: ";
  if (opts.coarse())
    stream << "coarse-grained (" << opts.num_workers << " workers), " ;
  else if (opts.num_workers_max > 1 && opts.num_workers == 0)
    stream << "coarse-grained (auto), ";

  if (opts.num_ranks > 1 && opts.num_threads > 1)
  {
    stream << "hybrid MPI+PTHREADS (" << opts.num_ranks <<  " ranks x " <<
        opts.num_threads <<  " threads)";
  }
  else if (opts.num_ranks > 1 && opts.num_threads_max > 1 && opts.num_threads == 0)
  {
    stream << "hybrid MPI (" << opts.num_ranks <<  " ranks) + PTHREADS (auto)";
  }
  else if (opts.num_ranks > 1)
    stream <<  "MPI (" << opts.num_ranks << " ranks)";
  else if (opts.num_threads > 1)
    stream << "PTHREADS (" << opts.num_threads << " threads)" ;
  else if (opts.num_threads == 0 && opts.num_threads_max > 1)
    stream << "PTHREADS (auto)" ;
  else
    stream << "NONE/sequential";

  if (opts.num_threads > 1)
    stream << ", thread pinning: " << (opts.thread_pinning ? "ON" : "OFF");
  stream << endl;

  stream << endl;

  return stream;
}
