/*
    Copyright (C) 2017-2019 Alexey Kozlov, Alexandros Stamatakis, Diego Darriba, Tomas Flouri

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU Affero General Public License as
    published by the Free Software Foundation, either version 3 of the
    License, or (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Affero General Public License for more details.

    You should have received a copy of the GNU Affero General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

    Contact: Alexey Kozlov <Alexey.Kozlov@h-its.org>,
    Heidelberg Institute for Theoretical Studies,
    Schloss-Wolfsbrunnenweg 35, D-69118 Heidelberg, Germany
*/
#include <algorithm>
#include <chrono>
#include <cstdint>

#include <memory>

#include <corax/corax.h>
#include "corax/corax_model.h"
#include "difficulty.h"

#include "version.h"
#include "common.h"

#include "MSA.hpp"
#include "Options.hpp"
#include "CommandLineParser.hpp"
#include "Optimizer.hpp"
#include "PartitionInfo.hpp"
#include "PartitionedMSAView.hpp"
#include "ParsimonyMSA.hpp"
#include "TreeInfo.hpp"
#include "io/file_io.hpp"
#include "io/binary_io.hpp"
#include "ParallelContext.hpp"
#include "loadbalance/LoadBalancer.hpp"
#include "loadbalance/CoarseLoadBalancer.hpp"
#include "bootstrap/BootstrapGenerator.hpp"
#include "bootstrap/BootstopCheck.hpp"
#include "bootstrap/TransferBootstrapTree.hpp"
#include "bootstrap/EbgSupportTree.hpp"
#include "bootstrap/ShSupportTree.hpp"
#include "bootstrap/IcSupportTree.hpp"
#include "bootstrap/ConsensusTree.hpp"
#include "autotune/ResourceEstimator.hpp"
#include "ICScoreCalculator.hpp"
#include "topology/RFDistCalculator.hpp"
#include "topology/ConstraintTree.hpp"
#include "util/EnergyMonitor.hpp"
#include "adaptive/DifficultyPredictor.hpp"
#include "adaptive/StoppingCriterion.hpp"
#include "bootstrap/TCFSupportTree.hpp"
#include "topology/AuTest.hpp"
#include "modeltest/ModelTest.hpp"
#include "git_version.h"

#ifdef _RAXML_TERRAPHAST
#include "terraces/TerraceWrapper.hpp"
#endif

#ifdef _RAXML_JSON
#include "io/json.hpp"
#endif

using namespace std;

struct RaxmlWorker;

enum class RaxmlRunPhase
{
  start,
  mlsearch,
  bootstrap,
  finish
};

struct RaxmlInstance
{
  Options opts;
  shared_ptr<PartitionedMSA> parted_msa;
  unique_ptr<ParsimonyMSA> parted_msa_parsimony;
  map<BranchSupportMetric, shared_ptr<SupportTree> > support_trees;
  shared_ptr<ConsensusTree> consens_tree;

  TreeList start_trees;
  BootstrapReplicateList bs_reps;
  TreeList bs_start_trees;

  uintVector bs_seeds;

  /* shared list of parsimony trees used for difficulty prediction, starting trees etc. */
  TreeList pars_trees;
  unsigned int num_threads_parsimony;
  bool pars_spr_enabled;   /* apply parsimony SPRs after stepwise addition? */

  /* IDs of the trees that have been already inferred (eg after resuming from a checkpoint) */
  IDSet done_ml_trees;
  IDSet done_bs_trees;

  // load balancing
  PartitionAssignmentList proc_part_assign;
  unique_ptr<LoadBalancer> load_balancer;
  unique_ptr<CoarseLoadBalancer> coarse_load_balancer;

  // bootstopping convergence test, only autoMRE is supported for now
  unique_ptr<BootstopCheckMRE> bootstop_checker;
  bool bs_converged;

  bool resumed_from_checkpoint;
  RaxmlRunPhase run_phase;
  double used_wh;

  // au test instance
  shared_ptr<AuTest> au_test;

  // mapping taxon name -> tip_id/clv_id in the tree
  NameIdMap tip_id_map;

  // mapping tip_id in the tree (array index) -> sequence index in MSA
  IDVector tip_msa_idmap;

 // unique_ptr<TerraceWrapper> terrace_wrapper;

//  unique_ptr<RandomGenerator> starttree_seed_gen;
//  unique_ptr<RandomGenerator> bootstrap_seed_gen;

  unique_ptr<NewickStream> start_tree_stream;

  /* this is just a dummy random tree used for convenience, e,g, if we need tip labels or
   * just 'any' valid tree for the alignment at hand */
  Tree random_tree;

  /* topological constraint */
  Tree constraint_tree;

  MLTree ml_tree;

  unique_ptr<RFDistCalculator> dist_calculator;
  AncestralStatesSharedPtr ancestral_states;
  vector<vector<doubleVector>> persite_loglh;      // per-tree -> per-partition -> per-site
  doubleVector sh_support_values;

  /* external user-specified site weights (--site-weights option) */
  BootstrapReplicate ext_site_weights;

  shared_ptr<DifficultyPredictor> msa_diff_predictor;
  shared_ptr<StoppingCriterion> stop_criterion;

  /* ModelTest */
  unique_ptr<ModelTest> model_test;
  unsigned int num_threads_modeltest;

  vector<RaxmlWorker> workers;
  RaxmlWorker& get_worker() { return workers.at(ParallelContext::local_group_id()); }

  RaxmlInstance() : num_threads_parsimony(0), pars_spr_enabled(false), bs_converged(false),
      resumed_from_checkpoint(false), run_phase(RaxmlRunPhase::start), used_wh(0), num_threads_modeltest(0) {}
};

struct RaxmlWorker
{
  RaxmlWorker(RaxmlInstance& inst, unsigned int id) :
    instance(inst), worker_id(id) {}

  RaxmlInstance& instance;

  unsigned int worker_id;
//  TreeList start_trees;
//  BootstrapReplicateList bs_reps;
//  TreeList bs_start_trees;

  IDVector start_trees;
  IDVector bs_trees;
  PartitionAssignmentList proc_part_assign;

  Tree cur_bs_start_tree;
  BootstrapReplicate cur_bs_rep;

  size_t total_num_searches() const { return start_trees.size() + bs_trees.size(); }
};

void thread_infer_model(RaxmlInstance& instance, CheckpointManager& cm);

void print_banner()
{
  LOG_INFO << endl << "RAxML-NG v. " << RAXML_VERSION << " released on " << RAXML_DATE;
#ifdef RAXML_COMMIT_HASH
      LOG_INFO << " (commit " << RAXML_COMMIT_HASH << ")";
#endif
  LOG_INFO << " by The Exelixis Lab." << endl;
  LOG_INFO << "Developed by: Oleksiy M. Kozlov and Alexandros Stamatakis." << endl;
  LOG_INFO << "Contributors: Diego Darriba, Tomas Flouri, Benoit Morel, "
              "Sarah Lutteropp, Ben Bettisworth," << endl <<
              "              Julia Haag, Anastasis Togkousidis, Julius Wiegert, Christoph Stelz," << endl <<
              "              Johannes Hengstler, Luise Häuser." << endl;
  LOG_INFO << "Latest version: https://codeberg.org/amkozlov/raxml-ng" << endl;
  LOG_INFO << "Questions/problems/suggestions? "
              "Please visit: https://groups.google.com/forum/#!forum/raxml" << endl << endl;

#ifdef _RAXML_DEBUG_BUILD
  LOG_INFO << "\nWARNING: This is a debug build! Not all optimizations are enabled, performance may be degraded\n\n";
#endif

  LOG_INFO << "System: " << sysutil_get_cpu_model() << ", ";
  LOG_INFO << sysutil_get_cpu_cores() << " cores, ";
  LOG_INFO << sysutil_get_memtotal() / (1024*1024*1024) << " GB RAM";
  if (sysutil_task_cpu_cores(true) < sysutil_get_cpu_cores())
    LOG_INFO << " (allocated: " << sysutil_task_cpu_cores(true) << " physical cores)";
  LOG_INFO << endl << endl;
}

void init_part_info(RaxmlInstance& instance)
{
  auto& opts = instance.opts;

  instance.parted_msa = std::make_shared<PartitionedMSA>();
  auto& parted_msa = *instance.parted_msa;

  if (!sysutil_file_exists(opts.msa_file))
  {
    throw runtime_error("Alignment file not found: " + opts.msa_file);
  }

  /* process model file modifiers */
  auto model_file = opts.model_file;
  bool model_global = false;
  if (!sysutil_file_exists(model_file))
  {
    if (isprefixi(opts.model_file, "auto="))
      model_file = opts.model_file.substr(5);
    else if (isprefixi(opts.model_file, "all="))
    {
      model_file = opts.model_file.substr(4);
      model_global = true;
    }
  }

  /* check if we have a binary input file */
  if (opts.msa_format == FileFormat::binary ||
      (opts.msa_format == FileFormat::autodetect && RBAStream::rba_file(opts.msa_file)))
  {
    opts.msa_format = FileFormat::binary;

    if (opts.command == Command::sitelh &&  RBAStream::rba_version(opts.msa_file) < 5)
      throw runtime_error("RBA file version too old and can't be used with --sitelh command.");

    if (!opts.weights_file.empty() &&  RBAStream::rba_version(opts.msa_file) < 5)
      throw runtime_error("RBA file version too old and can't be used with --site-weights option.");

    if (!opts.model_file.empty() && !opts.auto_model())
    {
      LOG_WARN <<
          "WARNING: The model you specified on the command line (" << opts.model_file <<
                    ") will be ignored " << endl <<
          "         since the binary MSA file already contains a model definition." << endl <<
          "         If you want to change the model, please re-run RAxML-NG "  << endl <<
          "         with the original PHYLIP/FASTA alignment and --redo option."
          << endl << endl;
    }

    if (!opts.weights_file.empty())
    {
      LOG_WARN <<
          "WARNING: Alignment site weights file (" << opts.weights_file <<
                    ") will be ignored!" << endl <<
          "NOTE:    Custom site weights are not allowed in combination with RBA input."
          << endl << endl;
    }

    LOG_INFO_TS << "Loading binary alignment from file: " << opts.msa_file << endl;

    auto rba_elem = opts.use_rba_partload ? RBAStream::RBAElement::metadata : RBAStream::RBAElement::all;
    RBAStream bs(opts.msa_file);
    bs >> RBAStream::RBAOutput(parted_msa, rba_elem, nullptr);

    // binary probMSAs are not supported yet
    instance.opts.use_prob_msa = false;

    LOG_INFO_TS << "Alignment comprises " << parted_msa.taxon_count() << " taxa, " <<
        parted_msa.part_count() << " partitions and " <<
        parted_msa.total_length() << " patterns\n" << endl;

    LOG_INFO << parted_msa;

    LOG_INFO << endl;
  }
  /* check if model is a file */
  else if (sysutil_file_exists(model_file))
  {
    // read partition definitions from file
    try
    {
      RaxmlPartitionStream partfile(model_file, ios::in);
      partfile.ignore_range(model_global);
      partfile >> parted_msa;
    }
    catch(exception& e)
    {
      throw runtime_error("Failed to read partition file:\n" + string(e.what()));
    }
  }
  else if (opts.command == Command::modeltest || opts.auto_model())
  {
    // Use dummy model (will be overwritten by ModelTest)
    string dummy_model = "";
    if (opts.data_type == DataType::dna || opts.model_file == "DNA")
      dummy_model = "GTR+G";
    else if (opts.data_type == DataType::protein || opts.model_file == "AA")
      dummy_model = "LG+G";
    else if (opts.data_type == DataType::binary || opts.model_file == "BIN")
       dummy_model = "BIN+G";
    else
      throw runtime_error("Specify the datatype for model selection with --data-type [AA|DNA|BIN]");
    parted_msa.init_single_model(opts.data_type, dummy_model);
    opts.model_file = "auto";
  }
  else if (!opts.model_file.empty())
  {
    // create and init single pseudo-partition
    parted_msa.init_single_model(opts.data_type, opts.model_file);
  }
  else
    throw runtime_error("Please specify an evolutionary model with --model switch");

  assert(parted_msa.part_count() > 0);

  /* make sure that linked branch length mode is set for unpartitioned alignments */
  if (parted_msa.part_count() == 1)
  {
    opts.brlen_linkage = CORAX_BRLEN_LINKED;
    if (opts.safety_checks.isset(SafetyCheck::model) &&
        parted_msa.model(0).param_mode(CORAX_OPT_PARAM_BRANCH_LEN_SCALER) != ParamValue::undefined)
      throw runtime_error("Branch length scalers (+B) are not supported for non-partitioned models!");
  }

  /* in the scaled brlen mode, use ML optimization of brlen scalers by default */
  if (opts.brlen_linkage == CORAX_BRLEN_SCALED)
  {
    for (auto& pinfo: parted_msa.part_list())
      pinfo.model().set_param_mode_default(CORAX_OPT_PARAM_BRANCH_LEN_SCALER, ParamValue::ML);
  }

  int freerate_count = 0;

  for (const auto& pinfo: parted_msa.part_list())
  {
    LOG_DEBUG << "|" << pinfo.name() << "|   |" << pinfo.model().to_string() << "|   |" <<
        pinfo.range_string() << "|" << endl;

    if (pinfo.model().ratehet_mode() == CORAX_UTIL_MIXTYPE_FREE)
      freerate_count++;
  }

  if (parted_msa.part_count() > 1 && freerate_count > 0 &&
      opts.brlen_linkage == CORAX_BRLEN_LINKED)
  {
    throw runtime_error("LG4X and FreeRate models are not supported in linked branch length mode.\n"
        "Please use the '--brlen scaled' option to switch into proportional branch length mode.");
  }
}

void print_reduced_msa(const RaxmlInstance& instance, const PartitionedMSAView& reduced_msa_view)
{
  // save reduced MSA and partition files
  auto reduced_msa_fname = instance.opts.output_fname("reduced.phy");
  PhylipStream phy_stream(reduced_msa_fname);

  phy_stream << reduced_msa_view;

  LOG_INFO << "\nNOTE: Reduced alignment (with duplicates and gap-only sites/taxa removed) "
              "\nNOTE: was saved to: ";
  LOG_INFO << sysutil_realpath(reduced_msa_fname) << endl;

  // save reduced partition file
  if (sysutil_file_exists(instance.opts.model_file))
  {
    auto reduced_part_fname = instance.opts.output_fname("reduced.partition");
    RaxmlPartitionStream part_stream(reduced_part_fname, ios::out);

    part_stream << reduced_msa_view;

    LOG_INFO << "\nNOTE: The corresponding reduced partition file was saved to:\n";
    LOG_INFO << sysutil_realpath(reduced_part_fname) << endl;
  }
}

bool check_msa_global(const MSA& msa, const Options& opts)
{
  bool msa_valid = true;

  /* check taxa count */
  if (msa.size() < 4)
  {
    if (msa.size() == 3 && opts.command == Command::evaluate)
    {
      /* explicitly allow --evaluate for 3-taxa trees */
      LOG_WARN << "\nWARNING: Your alignment contains less than 4 sequences! " << endl;
    }
    else
    {
      LOG_ERROR << "\nERROR: Your alignment contains less than 4 sequences! " << endl;
      msa_valid = false;
    }
  }

  /* check for duplicate taxon names */
  unsigned long stats_mask = CORAX_MSA_STATS_DUP_TAXA;

  corax_msa_stats_t * stats = corax_msa_compute_stats(msa.pll_msa(),
                                                        4,
                                                        corax_map_nt, // map is not used here
                                                        nullptr,
                                                        stats_mask);

  coraxlib_check_error("ERROR computing MSA stats");
  assert(stats);

  if (stats->dup_taxa_pairs_count > 0)
  {
    LOG_ERROR << endl;
    for (unsigned long c = 0; c < stats->dup_taxa_pairs_count; ++c)
    {
      auto id1 = stats->dup_taxa_pairs[c*2];
      auto id2 = stats->dup_taxa_pairs[c*2+1];
      LOG_ERROR << "ERROR: Sequences " << id1+1 << " and "
                << id2+1 << " have identical name: "
                << msa.label(id1) << endl;
    }
    LOG_ERROR << "\nERROR: Duplicate sequence names found: "
              << stats->dup_taxa_pairs_count << endl;

    msa_valid = false;
  }

  corax_msa_destroy_stats(stats);

  return msa_valid;
}

bool check_msa(RaxmlInstance& instance)
{
  LOG_VERB_TS << "Checking the alignment...\n";

  const auto& opts = instance.opts;
  auto& parted_msa = *instance.parted_msa;
  const auto& full_msa = parted_msa.full_msa();
  const auto pll_msa = full_msa.pll_msa();

  bool msa_valid = true;
  bool msa_corrected = false;
  PartitionedMSAView parted_msa_view(instance.parted_msa);

  vector<pair<size_t,size_t> > dup_taxa;
  vector<pair<size_t,size_t> > dup_seqs;
  IDVector dups_to_remove;
  IDSet seqs_to_remove;
  IDSet gap_seqs;

  /* check taxon names for invalid characters */
  if (opts.safety_checks.isset(SafetyCheck::msa_names))
  {
    const string invalid_chars = "[](),;:' \t\n";
    for (const auto& taxon: parted_msa.taxon_names())
    {
      if (taxon.find_first_of(invalid_chars) != std::string::npos)
      {
        size_t i = 0;
        auto fixed_name = taxon;
        while ((i = fixed_name.find_first_of(invalid_chars, i)) != std::string::npos)
          fixed_name[i++] = '_';
        parted_msa_view.map_taxon_name(taxon, fixed_name);
      }
    }

    msa_valid &= parted_msa_view.taxon_name_map().empty();
  }

  if (!parted_msa.unassigned_sites().empty())
  {
    auto extra_sites = parted_msa.unassigned_sites();
    if (opts.safety_checks.isset(SafetyCheck::msa_extra_cols))
    {
      LOG_ERROR << "\nERROR: Found " << extra_sites.size() <<
          " alignment site(s) which are not assigned to any partition:" << endl;

      for (size_t i = 0; i < extra_sites.size(); ++i)
      {
        LOG_ERROR << extra_sites[i] << " ";
        if (i >= 1000)
        {
          LOG_ERROR << "...";
          break;
        }
      }

      LOG_ERROR << "\nNOTE:  If you want to ignore these sites, "
          "please add '--force msa_extra_cols' option." << endl;

      msa_valid = false;
    }
    else
    {
      LOG_WARN << "\nWARNING: Found " << extra_sites.size() <<
          " alignment site(s) which are not assigned to any partition."
          " They will be ignored." << endl;
    }
  }

  /* check for duplicate sequences */
  if (opts.safety_checks.isset(SafetyCheck::msa_dups))
  {
    unsigned long stats_mask = CORAX_MSA_STATS_DUP_SEQS;

    corax_msa_stats_t * stats = corax_msa_compute_stats(pll_msa,
                                                          4,
                                                          corax_map_nt, // map is not used here
                                                          nullptr,
                                                          stats_mask);

    coraxlib_check_error("ERROR computing MSA stats");
    assert(stats);

    for (unsigned long c = 0; c < stats->dup_seqs_pairs_count; ++c)
    {
      dup_seqs.emplace_back(stats->dup_seqs_pairs[c*2],
                            stats->dup_seqs_pairs[c*2+1]);
    }

    corax_msa_destroy_stats(stats);
  }

  size_t total_gap_cols = 0;
  size_t part_num = 0;
  for (auto& pinfo: parted_msa.part_list())
  {
    /* check for invalid MSA characters */
    corax_msa_errors_t * errs = corax_msa_check(pinfo.msa().pll_msa(),
                                                pinfo.model().charmap(true));

    if (errs)
    {
      if (errs->invalid_char_count > 0 && pinfo.model().data_type() == DataType::protein)
      {
        auto old_errs = errs;

        /* try a relaxed map, e.g. allow non-standard amino acids */
        auto relaxed_charmap = pinfo.model().charmap(false);
        errs = corax_msa_check(pinfo.msa().pll_msa(), relaxed_charmap);

        if (errs->invalid_char_count == 0)
        {
          unordered_set<char> invalid_chars;
          auto namemap = pinfo.model().full_state_namemap();
          LOG_WARN << endl;
          LOG_WARN << "WARNING: ";
          if (parted_msa.part_count() > 1)
            LOG_WARN << "Partition " << part_num+1 << ": ";
          LOG_WARN << "Non-standard amino acids found and replaced: ";
          for (unsigned long c = 0; c < old_errs->invalid_char_count; ++c)
          {
            auto ic = old_errs->invalid_chars[c];
            if (!invalid_chars.count(ic))
            {
              /* keep it simple for now, but */
              auto mc = namemap[relaxed_charmap[(int) ic]];
              mc = (mc == "*") ? "X" : mc;
              LOG_WARN << (c > 0 ? ", " : "")  << ic << "->" << mc;
              invalid_chars.insert(ic);
            }
          }
          LOG_WARN << endl;
        }
        corax_msa_destroy_errors(old_errs);
      }

      if (errs->invalid_char_count > 0)
      {
        msa_valid = false;
        LOG_ERROR << endl;
        for (unsigned long c = 0; c < errs->invalid_char_count; ++c)
        {
          auto global_pos = parted_msa.full_msa_site(part_num, errs->invalid_char_pos[c]);
          LOG_ERROR << "ERROR: Invalid character in sequence " <<  errs->invalid_char_seq[c]+1
                    << " at position " <<  global_pos+1  << ": " << errs->invalid_chars[c] << endl;
        }
        part_num++;
        continue;
      }
      corax_msa_destroy_errors(errs);
    }
    else
      coraxlib_check_error("MSA check failed");


    /* Check for all-gap columns and sequences */
    if (opts.safety_checks.isset(SafetyCheck::msa_allgaps))
    {
      unsigned long stats_mask = CORAX_MSA_STATS_GAP_SEQS | CORAX_MSA_STATS_GAP_COLS;

      corax_msa_stats_t * stats = pinfo.compute_stats(stats_mask);

      if (stats->gap_cols_count > 0)
      {
        total_gap_cols += stats->gap_cols_count;
        std::vector<size_t> gap_cols(stats->gap_cols, stats->gap_cols + stats->gap_cols_count);
        if (gap_cols.size() < pinfo.msa().length() && opts.command != Command::sitelh &&
            opts.weights_file.empty())
        {
          /* Normally, we just remove all-gap columns immediately */
          pinfo.msa().remove_sites(gap_cols);
        }
        else
        {
          /* Special case: partition consists of all-gap columns only (no informative sites) ->
           * remove all-gap partition from the .reduced file, BUT keep it for the current run.
           * Same with --sitelh command or if we have a user-specified per-site weights file.
           * NOTE: all gap columns will be compressed into a single pattern -> no performance loss */
          parted_msa_view.exclude_sites(part_num, gap_cols);
        }
      }

      std::set<size_t> cur_gap_seq(stats->gap_seqs, stats->gap_seqs + stats->gap_seqs_count);

      if (!part_num)
      {
        gap_seqs = cur_gap_seq;
      }
      else
      {
        for(auto it = gap_seqs.begin(); it != gap_seqs.end();)
        {
          if(cur_gap_seq.find(*it) == cur_gap_seq.end())
            it = gap_seqs.erase(it);
          else
            ++it;
        }
      }

      corax_msa_destroy_stats(stats);
    }

    part_num++;
  }

  if (total_gap_cols > 0)
  {
    LOG_WARN << "\nWARNING: Fully undetermined columns found: " << total_gap_cols << endl;
    msa_corrected = true;
  }

  if (!gap_seqs.empty())
  {
    LOG_WARN << endl;
    for (auto c : gap_seqs)
    {
      parted_msa_view.exclude_taxon(c);
      LOG_VERB << "WARNING: Sequence #" << c+1 << " (" << parted_msa.taxon_names().at(c)
               << ") contains only gaps!" << endl;
    }
    LOG_WARN << "WARNING: Fully undetermined sequences found: " << gap_seqs.size() << endl << endl;
    switch (opts.allgap_seqs_action)
    {
      case AbnormalSequenceAction::keep:
        LOG_INFO << "NOTE: Fully undetermined sequences were kept for the tree search." << endl;
        break;
      case AbnormalSequenceAction::regraft:
      case AbnormalSequenceAction::remove:
        seqs_to_remove.insert(gap_seqs.cbegin(), gap_seqs.cend());
        LOG_INFO << "NOTE: Fully undetermined sequences were removed, "
                 << (opts.allgap_seqs_action == AbnormalSequenceAction::regraft ?
                       "but will be regrafted into" : "and will NOT appear in")
                 << " the final tree." << endl;
        break;
      case AbnormalSequenceAction::error:
        LOG_ERROR << "ERROR: Fully undetermined sequences found!" << endl;
        LOG_ERROR << "HINT:  Add '--extra seq-allgap-remove' to automatically remove (ignore) them." << endl;
        msa_valid = false;
        break;
    }
  }

  if (!dup_seqs.empty())
  {
    size_t dup_count = 0;
    LOG_WARN << endl;
    for (const auto& p: dup_seqs)
    {
      /* ignore gap-only sequences */
      if (gap_seqs.count(p.first) || gap_seqs.count(p.second))
        continue;

      ++dup_count;

      /* leave at least 4 taxa as this is the minimum required for tree search */
      bool to_remove = parted_msa_view.taxon_count() > 4;
      if (to_remove)
      {
        parted_msa_view.exclude_taxon(p.second);
        dups_to_remove.emplace_back(p.second);
      }

      const auto orig_taxon_name = parted_msa.taxon_names().at(p.first);
      const auto dup_taxon_name = parted_msa.taxon_names().at(p.second);

      if (to_remove && opts.dup_seqs_action == AbnormalSequenceAction::regraft)
        parted_msa.mark_dup_seq(dup_taxon_name, p.first);

      LOG_WARN << "WARNING: Sequences " << orig_taxon_name << " and " << dup_taxon_name
               << " are exactly identical!" << endl;
    }
    if (dup_count > 0)
    {
      LOG_WARN << "WARNING: Duplicate sequences found: " << dup_count << endl << endl;
      switch (opts.dup_seqs_action)
      {
        case AbnormalSequenceAction::keep:
          LOG_INFO << "NOTE: Duplicate sequences were kept for the tree search." << endl;
          break;
        case AbnormalSequenceAction::regraft:
        case AbnormalSequenceAction::remove:
          if (!dups_to_remove.empty())
          {
            seqs_to_remove.insert(dups_to_remove.cbegin(), dups_to_remove.cend());
            LOG_INFO << "NOTE: Duplicate sequences were removed, "
                     << (opts.dup_seqs_action == AbnormalSequenceAction::regraft ?
                           "but will be regrafted into" : "and will not appear in")
                     << " the final tree." << endl;
          }
          break;
        case AbnormalSequenceAction::error:
          LOG_ERROR << "ERROR: Duplicate sequences found! " << endl;
          msa_valid = false;
          break;
      }
    }
  }

  if (!instance.opts.nofiles_mode && (msa_corrected || !parted_msa_view.identity()))
  {
    print_reduced_msa(instance, parted_msa_view);
  }

  if (!seqs_to_remove.empty())
    parted_msa.remove_taxa(seqs_to_remove);

  if (!parted_msa_view.taxon_name_map().empty())
  {
    LOG_ERROR << endl;
    for (auto& it: parted_msa_view.taxon_name_map())
      LOG_ERROR << "ERROR: Following taxon name contains invalid characters: " << it.first << endl;

    LOG_ERROR << endl;
    LOG_INFO << "NOTE: Following symbols are not allowed in taxa names to ensure Newick compatibility:\n"
                "NOTE: \" \" (space), \";\" (semicolon), \":\" (colon), \",\" (comma), "
                       "\"()\" (parentheses), \"'\" (quote). " << endl;
    LOG_INFO << "NOTE: Please either correct the names manually, or use the reduced alignment file\n"
                "NOTE: generated by RAxML-NG (see above).";
    LOG_INFO << endl;
  }

  return msa_valid;
}

size_t total_free_params(const RaxmlInstance& instance)
{
  const auto& parted_msa = *instance.parted_msa;
  size_t free_params = parted_msa.total_free_model_params();
  size_t num_parts = parted_msa.part_count();
  auto tree = BasicTree(parted_msa.taxon_count());
  auto num_branches = tree.num_branches();
  auto brlen_linkage = instance.opts.brlen_linkage;

  if (brlen_linkage == CORAX_BRLEN_LINKED)
    free_params += num_branches;
  else if (brlen_linkage == CORAX_BRLEN_SCALED)
    free_params += num_branches + num_parts - 1;
  else if (brlen_linkage == CORAX_BRLEN_UNLINKED)
    free_params += num_branches * num_parts;

  return free_params;
}

void check_models(const RaxmlInstance& instance)
{
  const auto& opts = instance.opts;
  bool zero_freqs = false;

  for (const auto& pinfo: instance.parted_msa->part_list())
  {
    auto stats = pinfo.stats();
    auto model = pinfo.model();
    auto freq_mode = model.param_mode(CORAX_OPT_PARAM_FREQUENCIES);
    const auto& freqs = freq_mode == ParamValue::empirical ? stats.emp_base_freqs : model.base_freqs(0);

    // check for non-recommended model combinations
    if (opts.safety_checks.isset(SafetyCheck::model_lg4_freqs))
    {
      if ((model.name() == "LG4X" || model.name() == "LG4M") &&
          model.param_mode(CORAX_OPT_PARAM_FREQUENCIES) != ParamValue::model)
      {
        throw runtime_error("Partition \"" + pinfo.name() +
                            "\": You specified LG4M or LG4X model with shared stationary based frequencies (" +
                            model.to_string(false) + ").\n"
                            "Please be warned, that this is against the idea of LG4 models "
                            "and hence it's not recommended!" + "\n"
                            "If you know what you're doing, you can add --force command line switch "
                            "to disable this safety check.");
      }
    }

    // check for zero state frequencies
    if (opts.safety_checks.isset(SafetyCheck::model_zero_freqs))
    {
      if (freq_mode == ParamValue::empirical || freq_mode == ParamValue::user)
      {
        for (unsigned int i = 0; i < freqs.size(); ++i)
        {
          if (freqs[i] < CORAX_EIGEN_MINFREQ)
          {
            if (!zero_freqs)
            {
              LOG_WARN << endl;
              zero_freqs = true;
            }

            LOG_WARN << "WARNING: State " << to_string(i) <<
                (instance.parted_msa->part_count() > 1 ? " in partition " + pinfo.name() : "") <<
                " has very low frequency (" << FMT_PREC9(freqs[i]) << ")!" << endl;

            LOG_VERB << "Base frequencies: ";
            for (unsigned int j = 0; j < freqs.size(); ++j)
              LOG_VERB << FMT_PREC9(freqs[j]) <<  " ";
            LOG_VERB << endl;
          }
        }
      }
    }

    // check for user-defined state frequencies which do not sum up to one
    if (opts.safety_checks.isset(SafetyCheck::model_invalid_freqs))
    {
      if (freq_mode == ParamValue::user)
      {
        double sum = 0.;
        for (unsigned int i = 0; i < freqs.size(); ++i)
          sum += freqs[i];

        if (fabs(sum - 1.0) > 0.01)
        {
          LOG_ERROR << "\nBase frequencies: ";
          for (unsigned int j = 0; j < freqs.size(); ++j)
            LOG_ERROR << FMT_PREC9(freqs[j]) <<  " ";
          LOG_ERROR << endl;

          throw runtime_error("User-specified stationary base frequencies"
                              " in partition " + pinfo.name() + " do not sum up to 1.0!\n"
                              "Please provide normalized frequencies.");
        }
      }
    }

    if (model.num_submodels() > 1 &&
        (model.param_mode(CORAX_OPT_PARAM_FREQUENCIES) == ParamValue::ML ||
         model.param_mode(CORAX_OPT_PARAM_SUBST_RATES) == ParamValue::ML))
    {
      throw runtime_error("Invalid model " + model.to_string(false) + " in partition " + pinfo.name() + ":\n"
                          "Mixture models with ML estimates of rates/frequencies are not supported yet!");
    }

    // check partitions which contain invariant sites and have ascertainment bias enabled
    if (opts.safety_checks.isset(SafetyCheck::model_asc_bias))
    {
      if (model.ascbias_type() != AscBiasCorrection::none && stats.inv_count() > 0)
      {
        throw runtime_error("You enabled ascertainment bias correction for partition " +
                             pinfo.name() + ", but it contains " +
                             to_string(stats.inv_count()) + " invariant sites.\n"
                            "This is not allowed! Please either remove invariant sites from MSA "
                            "or disable ascertainment bias correction.");
      }
    }
  }

  if (zero_freqs)
  {
    LOG_WARN << endl << "WARNING: Some states have very low frequencies, "
        "which might lead to numerical issues!" << endl;
  }

  /* Check for extreme cases of overfitting (K >= n) */
  if (opts.safety_checks.isset(SafetyCheck::model_overfit))
  {
    if (instance.parted_msa->part_count() > 1)
    {
      size_t model_free_params = instance.parted_msa->total_free_model_params();
      size_t free_params = total_free_params(instance);
      size_t sample_size = instance.parted_msa->total_sites();
      string errmsg = "Number of free parameters (K=" + to_string(free_params) +
          ") is larger than alignment size (n=" + to_string(sample_size) + ").\n" +
          "       This might lead to overfitting and compromise tree inference results!\n" +
          "       Please consider revising your partitioning scheme, conducting formal model selection\n" +
          "       and/or using linked/scaled branch lengths across partitions.\n" +
          "NOTE:  You can disable this check by adding the --force option.\n";

      if (free_params >= sample_size)
      {
        if (model_free_params >= sample_size ||
            instance.opts.brlen_linkage == CORAX_BRLEN_UNLINKED)
        {
          throw runtime_error(errmsg);
        }
        else
          LOG_WARN << endl << "WARNING: " << errmsg << endl;
      }
    }
  }
}

void check_tree(const PartitionedMSA& msa, const Tree& tree, bool require_binary)
{
  auto missing_taxa = 0;
  auto duplicate_taxa = 0;

  if (require_binary && !tree.binary())
  {
    throw runtime_error("Binary tree expected, but a tree with multifurcations provided!");
  }

  if (msa.taxon_count() > tree.num_tips())
    throw runtime_error("Alignment file contains more sequences than expected");
  else if (msa.taxon_count() != tree.num_tips())
    throw runtime_error("Some taxa are missing from the alignment file");

  unordered_set<string> tree_labels;
  unordered_set<string> msa_labels(msa.taxon_names().cbegin(), msa.taxon_names().cend());

  for (const auto& tip: tree.tip_labels())
  {
    if (!tree_labels.insert(tip.second).second)
    {
      LOG_ERROR << "ERROR: Taxon name appears more than once in the tree: " << tip.second << endl;
      duplicate_taxa++;
    }

    if (msa_labels.count(tip.second) == 0)
    {
      LOG_ERROR << "ERROR: Taxon name not found in the alignment: " << tip.second << endl;
      missing_taxa++;
    }
  }

  if (duplicate_taxa > 0)
    throw runtime_error("Tree contains duplicate taxon names (see above)!");

  if (missing_taxa > 0)
    throw runtime_error("Please check that sequence labels in the alignment and in the tree file are identical!");

  /* check for negative branch length */
  for (const auto& branch: tree.topology())
  {
    if (branch.length < 0.)
      throw runtime_error("Tree file contains negative branch lengths!");
  }
}

/* This function is called after MPI init, but before thread init, MSA loading etc. */
void check_options_early(Options& opts)
{
  auto num_procs = opts.num_ranks * (opts.num_threads > 0 ? opts.num_threads : opts.num_threads_max);

#ifndef _RAXML_PTHREADS
  if (opts.num_threads > 1) {
      throw OptionException("Requested more than one thread, but this version of RAxML-NG is not built with threading support.\n"
                            "       Use --threads 1 or rebuild with cmake -DUSE_PTHREADS=ON.");
  }
#endif

  if (!opts.weights_file.empty() && !sysutil_file_exists(opts.weights_file))
    throw runtime_error("Site weights file not found: " + opts.weights_file);

  if (!opts.constraint_tree_file.empty() &&
      ((opts.start_trees.count(StartingTree::parsimony) > 0 ||
       opts.start_trees.count(StartingTree::user) > 0) && opts.use_old_constraint))
  {
    throw runtime_error(" User and parsimony starting trees are not supported in combination with "
                        "constrained tree inference.\n"
                        "       Please use random starting trees instead.");
  }

  if (opts.num_workers > num_procs)
  {
    throw OptionException("The specified number of parallel tree searches (" +
                          to_string(opts.num_workers) +
                          ") is higher than the number of available threads (" +
                          to_string(num_procs) + ")");
  }

  /* check for unsupported coarse-grained topology */
  if (opts.coarse() && opts.num_ranks > opts.num_workers)
  {
    throw runtime_error("Unsupported parallelization topology!\n"
                        "NOTE:  Multiple MPI ranks per worker are not allowed in coarse-grained mode.\n");
  }

  if (opts.coarse() && (opts.num_ranks * opts.num_threads % opts.num_workers != 0))
  {
    throw OptionException("The specified number of threads (" +
                          to_string(opts.num_ranks * opts.num_threads) +
                          ") is not a multiple of the number of parallel tree searches (" +
                          to_string(opts.num_workers) + ")\n" +
                          "HINT:  Consider using --workers auto{" + to_string(opts.num_workers) + "}");
  }

  /* writing interim result files is not supported in coarse+MPI mode -> too much hassle */
  if (opts.coarse() && opts.num_ranks > 1)
    opts.write_interim_results = false;

  if (opts.command == Command::ancestral || opts.command == Command::mutmap)
  {
    if (opts.use_pattern_compression)
      throw runtime_error("Pattern compression is not supported in ancestral state reconstruction mode!");
    if (opts.use_repeats)
      throw runtime_error("Site repeats are not supported in ancestral state reconstruction mode!");
    if (opts.num_ranks > 1)
      throw runtime_error("MPI parallelization is not supported in ancestral state reconstruction mode!");
  }

  if (opts.command == Command::sitelh)
  {
    if (opts.num_ranks > 1)
      throw runtime_error("MPI parallelization is not supported in per-site likelihood computation mode!");
    if (!opts.weights_file.empty())
      throw runtime_error("Custom site weights are not supported in per-site likelihood computation mode!");
  }

  /* disable pythia if command cannot use difficulty score */
  opts.use_pythia &= (opts.command == Command::parse || opts.command == Command::search ||
                      opts.command == Command::bootstrap || opts.command == Command::all ||
                      opts.command == Command::pythia || opts.command == Command::start);

  if (opts.use_pythia && !opts.use_pattern_compression)
  {
    throw runtime_error("Pythia and adaptive tree search require pattern compression!\n"
                        "HINT:  Add '--adaptive off' to disable Pythia.\n");
  }

  /* autodetect if we can use partial RBA loading */
  opts.use_rba_partload &= (opts.num_ranks > 1 && opts.num_workers == 1);          // only useful for fine-grain MPI runs
  opts.use_rba_partload &= (!opts.start_trees.count(StartingTree::parsimony) &&
                            !opts.start_trees.count(StartingTree::adaptive) );    // does not work with parsimony
  opts.use_rba_partload &= (opts.command == Command::search ||                    // currently doesn't work with bootstrap
                            opts.command == Command::evaluate ||
                            opts.command == Command::ancestral);
  opts.use_rba_partload &= !opts.auto_model();                                    // currently does not work with modeltesting

  LOG_DEBUG << "RBA partial loading: " << (opts.use_rba_partload ? "ON" : "OFF") << endl;

  /* disable stopping rule with MPI (not implemented yet)*/
  if (opts.num_ranks > 1 && opts.stopping_rule != StoppingRule::none)
  {
    LOG_WARN << endl << "WARNING: Stopping rule is not supported with MPI and has been automatically disabled."
             << endl << endl;
    opts.stopping_rule = StoppingRule::none;
  }

  if (opts.command == Command::modeltest && opts.num_workers > 1)
  {
    LOG_WARN << endl << "WARNING: The --workers option is ignored in model selection mode."
             << endl << endl;
  }

  if (!opts.constraint_tree_file.empty() &&
        (opts.allgap_seqs_action != AbnormalSequenceAction::keep ||
         opts.dup_seqs_action != AbnormalSequenceAction::keep))
  {
    throw runtime_error("Duplicate and all-gap sequences must be kept if the constraint tree is specified!\n"
                        "HINT:  Add '--extra seq-allgap-keep,seq-dup-keep'\n");
  }

}

void check_options(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;

  /* check that all outgroup taxa are present in the alignment */
  if (!opts.outgroup_taxa.empty())
  {
    NameList missing_taxa;
    for (const auto& ot: opts.outgroup_taxa)
    {
      if (!instance.parted_msa->has_taxon(ot, true))
        missing_taxa.push_back(ot);
    }

    if (!missing_taxa.empty())
    {
      LOG_ERROR << "ERROR: Following taxa were specified as an outgroup "
                                                     "but are missing from the alignment:" << endl;
      for (const auto& mt: missing_taxa)
        LOG_ERROR << mt << endl;
      LOG_ERROR << endl;
      throw runtime_error("Outgroup taxon not found.");
    }
  }

  /* auto-enable rate scalers for >2000 taxa */
  if (opts.safety_checks.isset(SafetyCheck::model_rate_scalers))
  {
    if (instance.parted_msa->taxon_count() > RAXML_RATESCALERS_TAXA &&
        !instance.opts.use_rate_scalers)
    {
      LOG_INFO << "\nNOTE: Per-rate scalers were automatically enabled to prevent numerical issues "
          "on taxa-rich alignments." << endl;
      LOG_INFO << "NOTE: You can use --force switch to skip this check "
          "and fall back to per-site scalers." << endl << endl;
      instance.opts.use_rate_scalers = true;
    }
  }

  if (opts.command == Command::modeltest && opts.override_gamma_mode.enabled)
  {
    LOG_WARN << endl << "WARNING: --gamma-mode does not affect MOOSE, please use --moose-options gamma-modes= instead."
             << endl << endl;
  }

  if (opts.override_gamma_mode.enabled && instance.opts.msa_format == FileFormat::binary &&
      !instance.resumed_from_checkpoint)
  {
    throw runtime_error( "--gamma-mode does not work with RBA files. "
        "Please recreate the RBA file with the correct gamma model instead.");
  }
}

void check_options_perf(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;

  /* check that we have enough patterns per thread - disabled in model selection mode  */
  if (opts.safety_checks.isset(SafetyCheck::perf_threads) && !opts.auto_model())
  {
    if (ParallelContext::master_rank() && ParallelContext::num_procs() > 1)
    {
      auto threads_per_worker = opts.num_threads * opts.num_ranks / opts.num_workers;
      StaticResourceEstimator resEstimator(*instance.parted_msa, instance.opts);
      auto res = resEstimator.estimate();
      if (threads_per_worker > res.num_threads_response)
      {
        LOG_WARN << endl;
        LOG_WARN << "WARNING: You might be using too many threads (" << threads_per_worker
                 <<  ") for your alignment with "
                 << (opts.use_pattern_compression ?
                        to_string(instance.parted_msa->total_patterns()) + " unique patterns." :
                        to_string(instance.parted_msa->total_sites()) + " alignment sites.")
                 << endl;
        LOG_WARN << "NOTE:    For the optimal throughput, please consider using fewer threads " << endl;
        LOG_WARN << "NOTE:    and parallelize across starting trees/bootstrap replicates." << endl;
        LOG_WARN << "NOTE:    As a general rule-of-thumb, please assign at least 200-1000 "
            "alignment patterns per thread." << endl << endl;

        if (threads_per_worker > 2 * res.num_threads_response)
        {
          throw runtime_error("Too few patterns per thread! "
                              "RAxML-NG will terminate now to avoid wasting resources.\n"
                              "NOTE:  Please reduce the number of threads (see guidelines above).\n"
                              "NOTE:  This check can be disabled with the '--force perf_threads' option.");
        }
      }
    }
  }

  /* make sure we do not check for convergence too often in coarse-grained parallelization mode */
  instance.opts.bootstop_interval = std::max(opts.bootstop_interval, opts.num_workers * 2);
}

void check_oversubscribe(const RaxmlInstance& instance)
{
  const auto& opts = instance.opts;
  if (opts.safety_checks.isset(SafetyCheck::perf_threads))
  {
    size_t iters = 100;
    auto start = global_timer().elapsed_seconds();
    for (size_t i = 0; i < iters; ++i)
       ParallelContext::global_barrier();

    if (ParallelContext::master())
    {
      double sync_time = 1000. * (global_timer().elapsed_seconds() - start) / iters;

      LOG_DEBUG << endl << "BARRIER time: " << FMT_PREC6(sync_time) << " ms" << endl;

      /* empirical threshold: >5ms per barrier looks suspicious */
      if (sync_time > 5. + 0.1 * log2(ParallelContext::num_nodes()))
      {
          throw runtime_error("CPU core oversubscription detected! "
                              "RAxML-NG will terminate now to avoid wasting resources.\n"
                              "NOTE:  Details: https://github.com/amkozlov/raxml-ng/wiki/Parallelization#core-oversubscription\n"
                              "NOTE:  You can use '--force perf_threads' to disable this check, "
                              "but ONLY if you are 200% sure this is a false alarm!");
      }
    }
  }
}

void autotune_threads(RaxmlInstance& instance)
{
  auto& opts = instance.opts;

  instance.num_threads_modeltest = opts.num_threads;

  /* user provided fixed values for threads and workers */
  if (opts.num_workers > 0 && opts.num_threads > 0)
    return;

  StaticResourceEstimator resEstimator(*instance.parted_msa, instance.opts);
  auto res = resEstimator.estimate();
  unsigned int est_threads_throughput = (unsigned int) res.num_threads_throughput;
  unsigned int est_threads_response = (unsigned int) res.num_threads_response;
  auto num_ranks = opts.num_ranks;

  LOG_DEBUG << "Recommended threads (response/balanced/throughput): " <<
      res.num_threads_response << " / " << res.num_threads_balanced <<
      " / " << res.num_threads_throughput << endl << endl;

  unsigned int num_bs_searches = opts.num_bootstrap_ml_trees();
  unsigned int max_workers = std::max(opts.num_searches, num_bs_searches);
  unsigned int max_workers_mem = (unsigned int) floor(0.9 * num_ranks * sysutil_get_memtotal() / res.total_mem_size);
  max_workers = std::min(max_workers, max_workers_mem);
  max_workers = std::min(max_workers, opts.num_workers_max);

  if (opts.use_rba_partload) max_workers = 1;

  if (opts.num_workers == 0)
  {
    if (max_workers > 1)
    {
      auto rank_threads = opts.num_threads > 0 ? opts.num_threads : opts.num_threads_max;
      auto opt_workers = std::max(rank_threads / est_threads_throughput, 1u);
      opt_workers *= num_ranks;
      opts.num_workers = std::min(opt_workers, max_workers);

      while (num_ranks*opts.num_threads % opts.num_workers != 0)
        opts.num_workers--;

      /* make sure we have integer number of workers per rank */
      opts.num_workers -= opts.num_workers % num_ranks;

      opts.num_workers = std::max(opts.num_workers, 1u);

      /* workers spanning multiple MPI ranks are not supported atm -> check for this */
      if (opts.num_workers > 1 && opts.num_workers < num_ranks)
      {
        if (num_ranks <= max_workers)
          opts.num_workers = num_ranks;
        else
          opts.num_workers = 1;
      }
    }
    else
      opts.num_workers = 1;
  }

  assert(opts.num_workers > 0);
  assert(opts.num_workers == 1 || opts.num_workers % num_ranks == 0);

  unsigned int workers_per_rank = std::max(opts.num_workers / num_ranks, 1u);
  if (opts.num_threads == 0)
  {
    auto opt_rank_threads = std::max(est_threads_response * opts.num_workers / num_ranks, 1u);
    opts.num_threads = opt_rank_threads <= opts.num_threads_max ?
        opt_rank_threads : (opts.num_threads_max / workers_per_rank) * workers_per_rank;

    opts.safety_checks.unset(SafetyCheck::perf_threads);
  }

  assert(opts.num_threads > 0);
  assert(opts.num_threads % workers_per_rank == 0);

  auto threads_per_worker = opts.num_threads * num_ranks / opts.num_workers;
  LOG_VERB << "\nParallelization autoconfig: " << opts.num_workers << " worker(s) x "
           << threads_per_worker << " thread(s)" << endl << endl;
}

void load_msa_weights(BootstrapReplicate& site_weights, PartitionedMSA& parted_msa, const Options& opts)
{
  /* load site weights from file */
  if (!opts.weights_file.empty())
  {
    LOG_VERB_TS << "Loading site weights... " << endl;

    FILE* f = fopen(opts.weights_file.c_str(), "r");
    if (!f)
      throw runtime_error("Unable to open site weights file: " + opts.weights_file);

    size_t num_sites = parted_msa.total_sites();
    doubleVector w;
    w.reserve(num_sites);
    const auto maxw = std::numeric_limits<double>::max();
    int fres;
    auto x = std::numeric_limits<double>::max();
    while ((fres = fscanf(f,"%le", &x)) != EOF)
    {
      if (!fres)
      {
        char buf[101];
        size_t c = fread(buf, 1, 100, f);
        buf[c] = 0;
        fclose(f);
        throw runtime_error("Invalid site weight entry found near: " + string(buf));
      }
      else if (x <= 0)
      {
        fclose(f);
        throw runtime_error("Non-positive site weight found: " + to_string(x) +
                            " (at position " + to_string(w.size()+1) + ")");
      }
      else if (x > maxw)
      {
        fclose(f);
        throw runtime_error("Site weight too large: " + to_string(x) +
                            " (max: " + to_string(maxw) + ")");
      }
      else
        w.push_back((double) x);
    }
    fclose(f);

    if (w.size() != num_sites)
    {
      throw runtime_error("Site weights file contains the wrong number of entries: " +
                          to_string(w.size()) + " (expected: " + to_string(num_sites) + ")" +
                          "\nPlease check that this file contains one positive integer per site: "
                          + opts.weights_file);
    }
    const size_t p_count = parted_msa.part_count();

    auto& wgt = site_weights.fp_site_weights;
    wgt.clear();
    wgt.resize(p_count);

    LOG_DEBUG_TS << "Re-mapping site weights to compressed patterns... " << endl;

    /* allocate per-partition weight vectors */
    for (size_t p_index = 0; p_index < p_count; ++p_index)
    {
      const size_t s_count = parted_msa.part_info(p_index).length();
      wgt[p_index].resize(s_count, 0.);
    }

    LOG_DEBUG_TS << "Aggregate site weights... " << endl;

    /* aggregate external per-site weights according to pattern weights in compressed MSA  */
    const auto& full_to_parted_sitemap = parted_msa.full_to_parted_sitemap();
    assert(full_to_parted_sitemap.size() == num_sites);
    size_t gsid = 0;  // global site ID in the uncompressed MSA
    for (const auto& coord: full_to_parted_sitemap)
    {
      /* coord.first = partition, coord.second = site (pattern) within partition */
      wgt[coord.first][coord.second] += w[gsid];
      ++gsid;
    }

  }
}

void load_msa(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;
  auto& parted_msa = *instance.parted_msa;

  LOG_INFO_TS << "Reading alignment from file: " << opts.msa_file << endl;

  /* load MSA */
  auto expected_data_type = parted_msa.model(0).data_type();
  auto msa = msa_load_from_file(opts.msa_file, opts.msa_format, opts, expected_data_type);

  if (!msa.size())
    throw runtime_error("Alignment file is empty!");

  LOG_INFO_TS << "Loaded alignment with " << msa.size() << " taxa and " <<
      msa.num_sites() << " sites" << endl;

  if (msa.probabilistic() && opts.use_prob_msa)
  {
    instance.opts.use_pattern_compression = false;
    instance.opts.use_tip_inner = false;
    instance.opts.use_repeats = false;
    instance.opts.use_pythia = false;
    instance.opts.safety_checks.unset(SafetyCheck::msa_dups);
    instance.opts.safety_checks.unset(SafetyCheck::msa_allgaps);

    if (parted_msa.part_count() > 1)
      throw runtime_error("Partitioned probabilistic alignments are not supported yet, sorry...");
  }
  else
    instance.opts.use_prob_msa = false;

  if (!check_msa_global(msa, instance.opts))
    throw runtime_error("Alignment check failed (see details above)!");

  parted_msa.full_msa(std::move(msa));

  LOG_VERB_TS << "Extracting partitions... " << endl;

  parted_msa.split_msa();

  /* check alignment */
  if (!check_msa(instance))
    throw runtime_error("Alignment check failed (see details above)!");

  if (opts.use_pattern_compression)
  {
    LOG_VERB_TS << "Compressing alignment patterns... " << endl;

    // the overhead is rather small, but could be disabled via a cmdline flag if needed
    bool store_backmap = true;

    parted_msa.compress_patterns(store_backmap);

    // temp workaround: since MSA pattern compression calls rand(), it will change all random
    // numbers generated afterwards. so just reset seed to the initial value to ensure that
    // starting trees, BS replicates etc. are the same regardless whether pat.comp is ON or OFF
    srand(opts.random_seed);
  }

//  if (parted_msa.part_count() > 1)
//    instance.terrace_wrapper.reset(new TerraceWrapper(parted_msa));

  parted_msa.set_model_empirical_params();

  check_models(instance);

  LOG_INFO << endl;

  LOG_INFO << "Alignment comprises " << parted_msa.part_count() << " partitions and "
           << parted_msa.total_length() << (opts.use_pattern_compression ? " patterns" : " sites")
           << endl << endl;

  LOG_INFO << parted_msa;

  LOG_INFO << endl;
}

void write_binary_msa_file(RaxmlInstance& instance, bool update = false)
{
  const auto& opts = instance.opts;
  const auto& parted_msa = *instance.parted_msa;

  if (ParallelContext::master_rank() &&
      !instance.opts.use_prob_msa && !instance.opts.binary_msa_file().empty())
  {
    auto binary_msa_fname = instance.opts.binary_msa_file();
    bool rba_exists = sysutil_file_exists(binary_msa_fname);
    if (rba_exists && !opts.redo_mode && opts.command != Command::parse && !update)
    {
      LOG_INFO << "NOTE: Binary MSA file already exists: " << binary_msa_fname << endl << endl;
    }
    else if (opts.command != Command::check)
    {
      RBAStream bs(binary_msa_fname);
      bs << parted_msa;
      LOG_INFO << "NOTE: Binary MSA file " << (rba_exists ? "updated" : "created")
               << ": " << binary_msa_fname << endl << endl;
    }
  }
}

void build_parsimony_msa(RaxmlInstance& instance, bool force = false)
{
  if (!instance.parted_msa_parsimony || force)
  {
    instance.parted_msa_parsimony.reset(new ParsimonyMSA(instance.parted_msa, instance.opts.simd_arch));
  }
}

// computes the number of searches for adaptive raxml
void autotune_start_trees(RaxmlInstance& instance)
{
  auto & opts = instance.opts;
  auto diff_pred = instance.msa_diff_predictor;
  double difficulty = instance.parted_msa->difficulty_score();
  bool adaptive = opts.start_trees.count(StartingTree::adaptive);

  if (!adaptive || opts.num_searches > 0)
    return;

  opts.start_trees.erase(StartingTree::adaptive);

  if (!diff_pred || difficulty < 0.)
  {
    /* difficulty prediction not avalailable -> fallback to defaults */
    opts.start_trees[StartingTree::random] = 10;
    opts.start_trees[StartingTree::parsimony] = 10;
  }
  else
  {
    if (opts.constraint_tree_file.empty() || !opts.use_old_constraint)
    {
      //int pars_trees = diff_pred->num_start_trees(difficulty, 10.0, 0.5, 0.3);
      if(opts.topology_opt_method == TopologyOptMethod::adafast)
      {
        opts.start_trees[StartingTree::random]    = 0;
        opts.start_trees[StartingTree::parsimony] = diff_pred->num_start_trees(difficulty, 10.0, 0.5, 0.3) +
                                                    diff_pred->num_start_trees(difficulty, 5.0, 0.5, 0.25);
      }
      else
      {
        opts.start_trees[StartingTree::random]    = diff_pred->num_start_trees(difficulty, 5.0, 0.5, 0.25);
        opts.start_trees[StartingTree::parsimony] = diff_pred->num_start_trees(difficulty, 10.0, 0.5, 0.3);
      }
    }
    else
      opts.start_trees[StartingTree::random] = 2 * diff_pred->num_start_trees(difficulty, 8.0, 0.5, 0.3);
  }

  for (const auto& it: opts.start_trees)
    opts.num_searches += it.second;
}


void reroot_tree_with_outgroup(const Options& opts, Tree& tree, bool add_root_node)
{
  if (!opts.outgroup_taxa.empty())
  {
    try
    {
      tree.reroot(opts.outgroup_taxa, add_root_node);
    }
    catch (std::runtime_error& e)
    {
      if (corax_errno == CORAX_TREE_ERROR_POLYPHYL_OUTGROUP)
        LOG_WARN << "WARNING: " << e.what() << endl << endl;
      else
        throw e;
    }
  }
}

void prune_duplicate_seqs(const RaxmlInstance& instance, Tree& tree)
{
  if (instance.parted_msa && !instance.parted_msa->dup_seq_map().empty())
  {
    NameList dup_tips;
    auto old_tips = tree.tip_ids();
    const auto msa_tax_names = instance.parted_msa->taxon_names();
    for (const auto& t: instance.parted_msa->dup_seq_map())
    {
      assert(t.second < msa_tax_names.size());
      const auto& dup_taxon_name = t.first;
      const auto& orig_taxon_name = msa_tax_names[t.second];

      if (old_tips.count(dup_taxon_name))
      {
        if (old_tips.count(orig_taxon_name)) {
          // original taxon in the tree -> remove duplicate
          dup_tips.emplace_back(t.first);
        } else {
          // original taxon not found -> rename duplicate to original
          tree.tip_label(old_tips.at(dup_taxon_name), orig_taxon_name);
        }
      }
    }
    tree.remove_tips(dup_tips);
  }
}

void regraft_duplicate_seqs(const RaxmlInstance& instance, Tree& tree)
{
  if (instance.parted_msa)
    tree.insert_tips(instance.parted_msa->dup_seq_map());
}

void postprocess_tree(const RaxmlInstance& instance, Tree& tree)
{
  regraft_duplicate_seqs(instance, tree);
  reroot_tree_with_outgroup(instance.opts, tree, true);
}

void prepare_tree(const RaxmlInstance& instance, Tree& tree)
{
  /* fix missing & outbound branch lengths */
  tree.fix_missing_brlens();
  tree.fix_outbound_brlens(instance.opts.brlen_min, instance.opts.brlen_max);

  /* make sure tip indices are consistent between MSA and pll_tree */
  assert(!instance.parted_msa->taxon_id_map().empty());
  tree.reset_tip_ids(instance.tip_id_map);
}

Tree generate_tree(const RaxmlInstance& instance, StartingTree type, unsigned int random_seed,
                   bool bootstrap = false)
{
  Tree tree;

  const auto& opts = instance.opts;
  const auto& parted_msa = *instance.parted_msa;

  switch (type)
  {
    case StartingTree::user:
    {
      assert(instance.start_tree_stream);

      /* parse the unrooted binary tree in newick format, and store the number
         of tip nodes in tip_nodes_count */
      *instance.start_tree_stream >> tree;

      LOG_DEBUG << "Loaded user starting tree with " << tree.num_tips() << " taxa from: "
                           << opts.tree_file << endl;

      prune_duplicate_seqs(instance, tree);

      if (opts.brlen_reset_usertree)
        tree.reset_brlens();

      check_tree(parted_msa, tree, true);

      if (!instance.constraint_tree.empty())
      {
        tree.reset_tip_ids(instance.tip_id_map);
        if (!instance.constraint_tree.compatible(tree))
        {
          throw runtime_error("User starting tree incompatible with the specified topological constraint!");
        }
      }

      break;
    }
    case StartingTree::random:
      /* no starting tree provided, generate a random one */

      if (instance.constraint_tree.empty())
        tree = Tree::buildRandom(parted_msa.taxon_names(), random_seed);
      else
        tree = Tree::buildRandomConstrained(parted_msa.taxon_names(), random_seed,
                                            instance.constraint_tree);

      LOG_VERB_TS << "Generated a RANDOM starting tree, seed: " << random_seed << endl;

      break;
    case StartingTree::parsimony:
    {
      unsigned int score;
      unique_ptr<ParsimonyMSA> bs_pmsa;

      /* in non-bayesian bootstrapping mode (with integer site weights),
       * we generate parsimony tree from the re-sampled replicate MSA */
      if (bootstrap && !instance.opts.bayesian_bootstrap)
      {
        BootstrapGenerator bg;
        auto bsrep = bg.generate(*instance.parted_msa, random_seed, false);

        bs_pmsa.reset(new ParsimonyMSA(instance.parted_msa, instance.opts.simd_arch,
                                       false, false, bsrep.uint_site_weights));
      }

      const ParsimonyMSA& pars_msa = bs_pmsa ? *bs_pmsa.get() : *instance.parted_msa_parsimony.get();
      tree = Tree::buildParsimonyConstrained(pars_msa, random_seed, instance.pars_spr_enabled, &score,
                                             instance.constraint_tree, instance.tip_msa_idmap);

      double avg_pars_brlen = ((double) score) / tree.num_branches() / pars_msa.part_msa().total_sites();

      if (opts.use_pars_brlen)
      {
        /* round brlen to account for precision loss in the Newick file.
         * this is required for MPI reproducibility since non-master ranks load start trees from file. */
        const unsigned int precision = logger().precision(LogElement::brlen);
        auto scaler = std::pow(10, precision);
        avg_pars_brlen = std::round(avg_pars_brlen * scaler) / scaler;
        avg_pars_brlen = std::max(avg_pars_brlen, opts.brlen_min);
        tree.reset_brlens(avg_pars_brlen);
      }

      LOG_WORKER_TS(LogLevel::verbose) << "Generated a PARSIMONY starting tree, seed: " << random_seed <<
          ", score: " << score << ", avg_brlen: " << FMT_BL(avg_pars_brlen) << endl;

      break;
    }
    default:
      sysutil_fatal("Unknown starting tree type: %d\n", type);
  }

  assert(!tree.empty());

  prepare_tree(instance, tree);

  return tree;
}

void load_start_trees(RaxmlInstance& instance, bool assert_count = false)
{
  const auto& opts = instance.opts;

  NewickStream ts(opts.start_tree_file(), std::ios::in);
  unsigned int i = 0;
  while (ts.peek() != EOF)
  {
    Tree tree;
    ts >> tree;
    i++;

    if (opts.brlen_reset_usertree)
      tree.reset_brlens();

    prepare_tree(instance, tree);
    instance.start_trees.emplace_back(tree);
  }

  if (opts.start_trees.count(StartingTree::user) > 0)
  {
    // in case of user starting trees, we do not know num_searches
    // until we read trees from the file. that's why we update num_searches here.
    assert(i >= opts.num_searches);
    instance.opts.num_searches = i;
  }
  else if (i != opts.num_searches)
  {
    if (assert_count)
       assert(i == opts.num_searches);
    else if (opts.safety_checks.isset(SafetyCheck::ckp_start_trees))
      throw runtime_error("Invalid number of starting trees in " + opts.start_tree_file() + "\n"
                          "Found: " +  to_string(i) + ", expected: " + to_string(opts.num_searches) +
                          "\n\nHINT:  Have you forgot --redo?");
  }
}

void load_checkpoint(RaxmlInstance &instance, CheckpointManager &cm)
{

  /* init checkpoint and set to the manager */
  cm.init_checkpoints(instance.random_tree, instance.parted_msa->models(),
          ParallelContext::calculate_workers_per_rank(instance.opts.num_workers));

  /* store Pythia MSA difficulty score in the checkpoint */
  cm.pythia_score(instance.parted_msa->difficulty_score());

  if (instance.opts.redo_mode) return;

  if (cm.read())
  {
    instance.resumed_from_checkpoint = true;
    LOG_INFO << "NOTE: Loaded checkpoint file: " << instance.opts.checkp_file() << endl;
  }
}

/** Distribute information from the loaded checkpoint across workers.
 *
 *  Happens separate from load_checkpoint because we need to load the
 *  checkpoint before modeltesting, but dissemination requires a different
 *  ParallelContext. */
void disseminate_checkpoint(RaxmlInstance &instance, CheckpointManager &cm)
{
  if (instance.opts.redo_mode) return;

  auto &ckpfile = cm.checkp_file();

  /* collect all trees inferred so far at master rank */
  cm.gather_ml_trees();
  cm.gather_bs_trees();

  // NB: consider BS trees from the previous run when performing bootstopping test
  if (instance.bootstop_checker)
  {
    auto bs_tree = instance.random_tree;
    for (auto &it: ckpfile.bs_trees)
    {
      bs_tree.topology(it.second.second);

      instance.bootstop_checker->add_bootstrap_tree(bs_tree);
    }
  }

  /* determine if we are in ML tree search or in bootstrapping phase */
  instance.run_phase = (ckpfile.ml_trees.size() >= instance.opts.num_searches)
                         ? RaxmlRunPhase::bootstrap
                         : RaxmlRunPhase::mlsearch;

  ParallelContext::mpi_broadcast(instance.run_phase);

  /* gather in-progress tree ids */
  auto &in_work_trees = instance.run_phase == RaxmlRunPhase::bootstrap
                          ? instance.done_bs_trees
                          : instance.done_ml_trees;
  for (auto &c: ckpfile.checkp_list)
  {
    if (c.tree_index > 0)
      in_work_trees.insert(c.tree_index);
  }

  /* in coarse+MPI mode, collect in-progress tree ids from all ranks */
  if (instance.opts.coarse() && ParallelContext::num_ranks() > 1)
  {
    auto worker_cb = [&in_work_trees](void *buf, size_t buf_size) -> size_t {
      return BinaryStream::serialize((char *) buf, buf_size, in_work_trees);
    };

    /* receive callback -> master rank */
    auto master_cb = [&in_work_trees](void *buf, size_t buf_size, size_t /* rank */) {
      BinaryStream bs((char *) buf, buf_size);

      IDSet recv_trees;
      bs >> recv_trees;
      in_work_trees.insert(recv_trees.cbegin(), recv_trees.cend());
    };

    ParallelContext::mpi_gather_custom(worker_cb, master_cb);
  }

  /* add in-progress tree ids to the "done" list, to exclude them from coarse load balancing */
  if (ParallelContext::master())
  {
    for (const auto &p: ckpfile.ml_trees)
      instance.done_ml_trees.insert(p.first);

    for (const auto &p: ckpfile.bs_trees)
      instance.done_bs_trees.insert(p.first);
  }

  if (ParallelContext::num_ranks() > 1)
  {
    ParallelContext::global_mpi_barrier();

    // broadcast done_start_trees + done_bs_trees
    ParallelContext::mpi_broadcast(instance.done_ml_trees);
    ParallelContext::mpi_broadcast(instance.done_bs_trees);
  }

  if (!instance.done_ml_trees.empty() || !instance.done_bs_trees.empty())
  {
    LOG_INFO_TS << "NOTE: Resuming execution from checkpoint " <<
        "(logLH: " << cm.checkpoint().loglh() <<
        ", ML trees: " << ckpfile.ml_trees.size() <<
        ", bootstraps: " << ckpfile.bs_trees.size() <<
        ")"
        << endl;
  }

  //    printf("DONE: %lu %lu\n", ParallelContext::rank_id(), instance.done_ml_trees.size());
}

void load_constraint(RaxmlInstance& instance)
{
  const auto& parted_msa = *instance.parted_msa;
  const auto& opts = instance.opts;

  if (!instance.opts.constraint_tree_file.empty())
  {
    if (!sysutil_file_exists(opts.constraint_tree_file))
      throw runtime_error("Constraint tree file not found: " + opts.constraint_tree_file);

    NewickStream nw_cons(instance.opts.constraint_tree_file, std::ios::in);
    Tree& cons_tree = instance.constraint_tree;

    LOG_INFO_TS << "Loading constraint tree from: " << opts.constraint_tree_file  << endl;
    nw_cons >> cons_tree;

    LOG_INFO_TS << "Loaded " <<
        (cons_tree.num_tips() == parted_msa.taxon_count() ? "" : "non-") <<
        "comprehensive constraint tree with " << cons_tree.num_tips() << " taxa" << endl << endl;

    if (cons_tree.num_tips() < 4)
      throw runtime_error("Constraint tree must have at least 4 taxa!");

    // check if taxa names are consistent between constraint tree and MSA
    {
      NameList missing_taxa;
      for (const auto& l: cons_tree.tip_labels())
      {
        if (!parted_msa.taxon_id_map().count(l.second))
          missing_taxa.push_back(l.second);;
      }

      if (!missing_taxa.empty())
      {
        stringstream ss;
        ss << "Following " << missing_taxa.size() <<
            " taxa present in the constraint tree can not be found in the alignment: " << endl;
        for (const auto& taxon: missing_taxa)
          ss << taxon << endl;
        throw runtime_error(ss.str());
      }
    }

//    /* branch lengths in constraint tree can be misleading, so just reset them to default value */
//    cons_tree.reset_brlens();

    if (cons_tree.num_tips() < parted_msa.taxon_count())
    {
      // incomplete constraint tree -> adjust tip IDs such that all taxa in the constraint tree
      // go before the remaining free taxa
      instance.tip_id_map.clear();
      instance.tip_msa_idmap.resize(parted_msa.taxon_count());
      auto cons_name_map = cons_tree.tip_ids();
      size_t seq_id = 0;
      size_t cons_tip_id = 0;
      size_t free_tip_id = cons_tree.num_tips();
      for (const auto& name: parted_msa.taxon_names())
      {
        auto tip_id = cons_name_map.count(name) ? cons_tip_id++ : free_tip_id++;
        instance.tip_id_map[name] = tip_id;
        instance.tip_msa_idmap[tip_id] = seq_id++;
      }
      assert(cons_tip_id == cons_tree.num_tips());
      assert(free_tip_id == instance.tip_id_map.size());
      assert(instance.tip_id_map.size() == parted_msa.taxon_count());

      // TMP: remove taxa not in constraint tree
      if (0)
      {
        PartitionedMSAView parted_msa_view(parted_msa);
        auto cons_tips = instance.constraint_tree.tip_ids();
        for (auto i = cons_tree.num_tips(); i < parted_msa.taxon_count(); ++i)
        {
          parted_msa_view.exclude_taxon(instance.tip_msa_idmap[i]);
        }
        print_reduced_msa(instance, parted_msa_view);
      }

      if (0)
      {
        ofstream fs("extra.txt");
        for (auto i = cons_tree.num_tips(); i < parted_msa.taxon_count(); ++i)
        {
          auto id = instance.tip_msa_idmap[i];
          fs << parted_msa.taxon_names().at(id) << "\n";
        }
      }

    }
    else if (cons_tree.binary() && !instance.opts.force_mode)
    {
      throw runtime_error("You provided a comprehensive, fully-resolved tree as a topological constraint.\n"
          "Since this is almost certainly not what you intended, RAxML-NG will now exit...");
    }

    /* make sure tip indices are consistent between MSA and pll_tree */
    cons_tree.reset_tip_ids(instance.tip_id_map);

//    corax_utree_show_ascii(&cons_tree.pll_utree_root(), CORAX_UTREE_SHOW_LABEL | CORAX_UTREE_SHOW_BRANCH_LENGTH |
//                                     CORAX_UTREE_SHOW_CLV_INDEX );
  }
}

void thread_start_trees(const RaxmlInstance& instance, TreeList& tree_list, StartingTree st_tree_type,
                        const uintVector& seeds, size_t offset, bool bootstrap = false)
{
  for (size_t i = 0; i < seeds.size(); ++i)
  {
    if (i % ParallelContext::num_threads() == ParallelContext::thread_id())
      tree_list[offset + i] = generate_tree(instance, st_tree_type, seeds[i], bootstrap);
  }
}

void build_trees_parallel(RaxmlInstance& instance, TreeList& tree_list, StartingTree tree_type,
                          size_t tree_count, unsigned int num_threads, bool bootstrap = false)
{
  const auto& opts = instance.opts;
  auto old_size = tree_list.size();
  tree_list.resize(old_size + tree_count);

  // init seeds
  uintVector seeds(tree_count);
  for (size_t i = 0; i < tree_count; ++i)
    seeds[i] = (unsigned int) rand();

  auto thread_fn = std::bind(thread_start_trees,
                             std::ref(instance),
                             std::ref(tree_list),
                             tree_type,
                             std::cref(seeds),
                             old_size,
                             bootstrap);

  if (!num_threads)
    num_threads = instance.num_threads_parsimony;
  assert(num_threads > 0);

  /* no fine-grained parsimony parallelization: #threads <= #trees */
  num_threads = std::min(num_threads, (unsigned int) tree_count);

  if (num_threads > 1 && tree_type == StartingTree::parsimony)
  {
    auto mem_per_thread = instance.parted_msa_parsimony->memsize_estimate();
    LOG_VERB << "Estimated memory per parsimony thread: " <<  mem_per_thread/1024/1024 << " MB" << endl;
    unsigned int num_threads_max = (unsigned int) floor(0.7 * sysutil_get_memtotal() / mem_per_thread);
    num_threads = std::min(num_threads, num_threads_max);
    LOG_INFO_TS << "Parallel parsimony: " << tree_count <<  " trees with " << num_threads << " threads" << endl;
  }
  ParallelContext::init_pthreads_custom(opts, thread_fn, num_threads, num_threads);
  thread_fn();
  ParallelContext::finalize_threads();
}


void build_start_trees(RaxmlInstance& instance, unsigned int num_threads = 0)
{
  auto& opts = instance.opts;
  const auto& parted_msa = *instance.parted_msa;

  /* all start trees were already generated/loaded -> return */
  if (instance.start_trees.size() >= instance.opts.num_searches)
    return;

  instance.pars_spr_enabled = opts.use_pars_spr;
  for (auto& st_tree: opts.start_trees)
  {
    auto st_tree_type = st_tree.first;
    auto& st_tree_count = st_tree.second;

    switch (st_tree_type)
    {
      case StartingTree::user:
        LOG_INFO_TS << "Loading user starting tree(s) from: " << opts.tree_file << endl;
        if (!sysutil_file_exists(opts.tree_file))
          throw runtime_error("File not found: " + opts.tree_file);
        instance.start_tree_stream.reset(new NewickStream(opts.tree_file, std::ios::in));
        break;
      case StartingTree::random:
        LOG_INFO_TS << "Generating " << st_tree_count << " random starting tree(s) with "
                    << parted_msa.taxon_count() << " taxa" << endl;
        break;
      case StartingTree::parsimony:
        build_parsimony_msa(instance);
        LOG_INFO_TS << "Generating " << st_tree_count << " parsimony starting tree(s) with "
                    << parted_msa.taxon_count() << " taxa" << endl;
        break;
      default:
        assert(0);
    }

    if (st_tree_type == StartingTree::parsimony && opts.use_par_pars)
    {
      size_t trees_to_generate = st_tree_count;

      if (instance.constraint_tree.empty() && !opts.use_pars_spr &&
          !instance.pars_trees.empty())
      {
        /* Try to reuse existing pars trees from pythia
         * - does not work with constraint tree
         * - does not work if we want to apply parsimony SPRs */
        for (size_t i = 0; (i < instance.pars_trees.size()) && trees_to_generate; i++)
        {
          instance.start_trees.emplace_back(instance.pars_trees.at(i));
          trees_to_generate--;
        }

        LOG_DEBUG_TS << "Reusing " << (st_tree_count - trees_to_generate)  << " parsimony trees; "
                     << "left to generate: " << trees_to_generate << endl;
      }

      if (trees_to_generate)
        build_trees_parallel(instance, instance.start_trees, st_tree_type, trees_to_generate, num_threads);
    }
    else
    {
      // init seeds
      uintVector seeds(st_tree_count);
      for (size_t i = 0; i < st_tree_count; ++i)
        seeds[i] = (unsigned int) rand();

      for (size_t i = 0; i < st_tree_count; ++i)
      {
        auto tree = generate_tree(instance, st_tree_type, seeds[i]);

        // TODO use universal starting tree generator
        if (st_tree_type == StartingTree::user)
        {
          if (instance.start_tree_stream->peek() != EOF)
          {
            st_tree_count++;
            opts.num_searches++;

            /* fake seed which will not be used for user starting trees */
            seeds.emplace_back(0);
          }
        }

        instance.start_trees.emplace_back(tree);
      }
    }
  }

  /* for now. parsimony-based SPRs are used exclusively for starting trees! */
  instance.pars_spr_enabled = false;

  if (::ParallelContext::master_rank())
  {
    NewickStream nw_start(opts.start_tree_file());
    for (auto const& tree: instance.start_trees)
      nw_start << tree;
  }
}

void predict_msa_difficulty(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;
  auto diff_pred = instance.msa_diff_predictor;
  double difficulty = instance.parted_msa->difficulty_score();

  if (difficulty < 0. && diff_pred && opts.use_pythia)
  {
    LOG_INFO_TS << "Adaptive mode: Predicting difficulty of the MSA ..." << endl;

    build_parsimony_msa(instance);
    build_trees_parallel(instance, instance.pars_trees, StartingTree::parsimony,
                         opts.diff_pred_pars_trees, instance.num_threads_parsimony);

    diff_pred->compute_msa_features(instance.parted_msa_parsimony.get());
    difficulty = diff_pred->predict_difficulty(instance.pars_trees);

    assert(difficulty >= 0.);

    instance.parted_msa->difficulty_score(difficulty);
  }

  if (difficulty >= 0.)
  {
    LOG_INFO_TS << "Predicted difficulty: " << difficulty << "\n" << endl;

    if (difficulty > 0.7)
    { // Warning printout statement for difficult dataset
      LOG_INFO << "WARNING! This dataset is considered hard-to-analyze in the sense that the phylogenetic signal is insufficient." << endl
            << "Adaptive RAxML-NG will execute a fast heuristic to quickly infer only a few out of the many equally likely topologies." << endl
            << "However, the results should not be considered as representatives for the true tree" << endl << endl ;
    }
  }
}

void override_gamma_model_if_needed(RaxmlInstance& instance)
{
  const auto &override_gamma = instance.opts.override_gamma_mode;

  if (override_gamma.enabled == false) return;

  bool no_gamma_partitions = true;

  for (auto &part : instance.parted_msa->part_list())
  {
    auto &model = part.model();
    if (model.ratehet_mode() != CORAX_UTIL_MIXTYPE_GAMMA) continue;

    no_gamma_partitions = false;
    model.gamma_mode(override_gamma.mode);
  }

  if (no_gamma_partitions)
  {
    const auto part_count = instance.parted_msa->part_count();
    LOG_WARN << endl
      << "WARNING: "
      << ((part_count > 1) ? "MSA does not contain partitions with a gamma model, --gamma-mode will not be effective."
                            : "The specified model is not a gamma model, --gamma-mode will not be effective.")
      << endl << endl;
  }
}

void load_parted_msa(RaxmlInstance& instance)
{
  init_part_info(instance);

  assert(instance.parted_msa);

  override_gamma_model_if_needed(instance);

  if (instance.opts.msa_format != FileFormat::binary)
    load_msa(instance);

  load_msa_weights(instance.ext_site_weights, *instance.parted_msa, instance.opts);

  // use MSA sequences IDs as "normalized" tip IDs in all trees
  instance.tip_id_map = instance.parted_msa->taxon_id_map();

  predict_msa_difficulty(instance);

  if (instance.opts.msa_format != FileFormat::binary)
    write_binary_msa_file(instance);
}

void balance_load(RaxmlInstance& instance)
{
  PartitionAssignment part_sizes;

  /* init list of partition sizes */
  size_t i = 0;
  for (auto const& pinfo: instance.parted_msa->part_list())
  {
    part_sizes.assign_sites(i, 0, pinfo.length(), pinfo.model().clv_entry_size());
    ++i;
  }

  instance.proc_part_assign =
      instance.load_balancer->get_all_assignments(part_sizes, ParallelContext::threads_per_group());
    /* only master process writes the log file */

  LOG_INFO_TS << "Data distribution: " << PartitionAssignmentStats(instance.proc_part_assign) << endl;
  LOG_VERB << endl << instance.proc_part_assign;
}

PartitionAssignmentList balance_load(RaxmlInstance& instance, const BootstrapReplicate& bsrep)
{
  /* This function is used to re-distribute sites across processes for each bootstrap replicate.
   * Since during bootstrapping alignment sites are sampled with replacement, some sites will be
   * absent from BS alignment. Therefore, site distribution computed for original alignment can
   * be suboptimal for BS replicates. Here, we recompute the site distribution, ignoring all sites
   * that are not present in BS replicate (i.e., have weight of 0 in part_site_weights).
   * */

  const auto& part_site_weights = bsrep.uint_site_weights;
  WeightVectorList comp_pos_map(part_site_weights.size());

  assert(!part_site_weights.empty());

  /* init list of partition sizes */
  PartitionAssignmentList assign_list;
  PartitionAssignment part_sizes;
  size_t i = 0;
  for (auto const& weights: part_site_weights)
  {
    /* build mapping from compressed indices to the original/uncompressed ones */
    comp_pos_map[i].reserve(weights.size());
    for (size_t s = 0; s < weights.size(); ++s)
    {
      if (weights[s] > 0)
      {
        comp_pos_map[i].push_back(s);
      }
    }

    LOG_DEBUG << "Partition #" << i << ": " << comp_pos_map[i].size() << endl;

    /* add compressed partition length to the list */
    part_sizes.assign_sites(i, 0, comp_pos_map[i].size(),
                            instance.parted_msa->model(i).clv_entry_size());
    ++i;
  }

  assign_list = instance.load_balancer->get_all_assignments(part_sizes,
                                                            ParallelContext::threads_per_group());

  LOG_VERB_TS << "Data distribution: " << PartitionAssignmentStats(assign_list) << endl;
  LOG_DEBUG << endl << assign_list;

  // translate partition range coordinates: compressed -> uncompressed
  for (auto& part_assign: assign_list)
  {
    for (auto& part_range: part_assign)
    {
      const auto& pos_map = comp_pos_map[part_range.part_id];
      const auto comp_start = part_range.start;
      const auto comp_end = comp_start + part_range.length - 1;

      part_range.start = (comp_start > 0) ? pos_map[comp_start] : 0;
      part_range.length = pos_map[comp_end] - part_range.start + 1;
    }
  }

//  LOG_VERB_TS << "(uncompressed) Data distribution: " << PartitionAssignmentStats(instance.proc_part_assign) << endl;
//  LOG_DEBUG << endl << instance.proc_part_assign;

  return assign_list;
}

void balance_load_coarse(RaxmlInstance& instance, const CheckpointFile& ckpfile)
{
  auto num_workers = ParallelContext::num_groups();

  CoarseAssignment todo_start_trees, todo_bs_trees;
  for (size_t i = 1; i <= instance.start_trees.size(); ++i)
  {
    if (!instance.done_ml_trees.count(i))
      todo_start_trees.push_back(i);
  }

  auto num_bs_trees = instance.opts.num_bootstrap_ml_trees();
  assert(num_bs_trees <= instance.bs_seeds.size());
  for (size_t i = 1; i <= num_bs_trees; ++i)
  {
    if (!instance.done_bs_trees.count(i))
      todo_bs_trees.push_back(i);
  }

  /* distribute ML and BS tree searches */
  CoarseAssignmentList start_tree_assign = instance.coarse_load_balancer->get_all_assignments(todo_start_trees, num_workers);
  CoarseAssignmentList bs_tree_assign = instance.coarse_load_balancer->get_all_assignments(todo_bs_trees, num_workers);

  assert(instance.workers.size() == ckpfile.checkp_list.size());
  for (size_t i = 0; i < instance.workers.size(); ++i)
  {
    auto& wrk = instance.workers[i];
    wrk.start_trees = start_tree_assign.at(wrk.worker_id);
    wrk.bs_trees = bs_tree_assign.at(wrk.worker_id);

    /* add current tree from a checkpoint */
    auto& ckp = ckpfile.checkp_list[i];
    auto& in_work_trees = instance.run_phase == RaxmlRunPhase::bootstrap ? wrk.bs_trees : wrk.start_trees;
    if (ckp.tree_index > 0)
      in_work_trees.insert(in_work_trees.begin(), ckp.tree_index);
  }

  LOG_INFO_TS << "Data distribution: max. searches per worker: "
              << instance.workers.at(0).total_num_searches() << endl;
}

void generate_bootstraps(RaxmlInstance& instance, const CheckpointFile& checkp)
{
  if (instance.opts.command == Command::bootstrap || instance.opts.command == Command::all ||
      instance.opts.command == Command::bsmsa)
  {
    assert(instance.parted_msa);

    bool is_bsmsa = instance.opts.command == Command::bsmsa;
    bool is_sh    = instance.opts.bs_metrics.count(BranchSupportMetric::sh_alrt);

    unsigned int num_bstrees = is_bsmsa ? 0 : instance.opts.num_bootstrap_pars_trees();
    unsigned int num_bsreps = instance.opts.num_bootstrap_msa_reps();

    LOG_VERB_TS << "Branch support: Will generate " << num_bsreps << " MSA replicates and "
                <<  num_bstrees << " parsimony trees." << endl;

    assert(num_bsreps >= num_bstrees);

    // init seeds
    auto& seeds = instance.bs_seeds;
    seeds.resize(num_bsreps);
    for (size_t i = 0; i < seeds.size(); ++i)
      seeds[i] = (unsigned int) rand();

    /* generate missing parsimony trees from the original MSA */
    if (instance.opts.num_pars_trees() > instance.pars_trees.size())
    {
      size_t trees_to_generate = instance.opts.num_pars_trees() - instance.pars_trees.size();

      build_parsimony_msa(instance);

      if (!instance.opts.use_par_pars)
      {
        for (size_t i = 0; i < trees_to_generate; ++i)
        {
          auto tree = generate_tree(instance, StartingTree::parsimony, (unsigned int) rand());
          instance.pars_trees.emplace_back(std::move(tree));
        }
      }
      else
      {
        build_trees_parallel(instance, instance.pars_trees, StartingTree::parsimony,
                             trees_to_generate, instance.num_threads_parsimony);
      }
    }

    /* in parallel parsimony mode, replicate MSAs will be generated later "just-in-time" */
    if (!instance.opts.use_par_pars || is_sh)
    {
      /* generate replicate alignments */
      BootstrapGenerator bg;
      for (size_t b = 0; b < num_bsreps; ++b)
      {
  //      /* check if this BS was already computed in the previous run and saved in checkpoint */
  //      if (b < checkp.bs_trees.size())
  //        continue;

        instance.bs_reps.emplace_back(bg.generate(*instance.parted_msa, seeds[b], instance.opts.bayesian_bootstrap));
      }
    }

    /* in parallel parsimony mode, BS starting trees will be generated later "just-in-time"... */
    if (!instance.opts.use_par_pars)
    {
      /* generate starting trees for bootstrap searches */
      auto start_tree_type = instance.opts.use_bs_pars ? StartingTree::parsimony : StartingTree::random;
      for (size_t b = 0; b < num_bstrees; ++b)
      {
        auto tree = generate_tree(instance, start_tree_type, seeds[b], true);

  //      if (b < checkp.bs_trees.size())
  //        continue;

        instance.bs_start_trees.emplace_back(std::move(tree));
      }
    }
    else if (instance.opts.bs_metrics.count(BranchSupportMetric::ebg) ||
             instance.opts.bs_metrics.count(BranchSupportMetric::pbs))
    {
      /* ... except with EBG/PBS: they do not run ML search, so we generate all trees now */
      build_trees_parallel(instance, instance.bs_start_trees, StartingTree::parsimony,
                           num_bstrees, instance.num_threads_parsimony, true);
    }
    else if (instance.opts.use_bs_pars && instance.opts.num_bootstrap_ml_trees() > 0)
    {
      /* initialize parsimony MSA for later use in BS starting tree generation */
      build_parsimony_msa(instance);
    }

  }
  RAXML_UNUSED(checkp); // might need it again for re-using previously computed replicates
}

void init_ancestral(RaxmlInstance& instance)
{
  if (instance.opts.command == Command::ancestral || instance.opts.command == Command::mutmap)
  {
    assert(!instance.start_trees.empty());

    const auto& parted_msa = *instance.parted_msa;
    const Tree& tree = instance.start_trees.at(0);

    instance.ancestral_states = make_shared<AncestralStates>(tree.num_inner(), parted_msa);
  }
}

void init_persite_loglh(RaxmlInstance& instance)
{
  if (instance.opts.command == Command::sitelh || instance.opts.command == Command::autest)
  {
    const auto& parted_msa = *instance.parted_msa;

    instance.persite_loglh.resize(instance.start_trees.size());

    for (auto& tree_slh: instance.persite_loglh)
    {
      for (const auto& pinfo: parted_msa.part_list())
        tree_slh.emplace_back(pinfo.msa().length());
    }
  }
}

void init_stop_criterion(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;
  if (opts.stopping_rule != StoppingRule::none)
  {
     /* Use Stopping rule only in the adaptive or the sRAxML-NG heuristics */
    if (opts.topology_opt_method != TopologyOptMethod::adaptive &&
        opts.topology_opt_method != TopologyOptMethod::simplified &&
        opts.topology_opt_method != TopologyOptMethod::adafast)
    {
      LOG_INFO << "Stopping criteria are only used in adaptive/fast and sRAxML-NG heuristics. "
               << "Hence disabled." << endl;

      /*
       * We will not set opts.stopping_rule = StoppingRule::none here, but instead clear
       * instance.stop_criterion and double-check it to disable stopping rules afterwards.
       * Search for: optimizer.disable_stopping_rule();
       */
      instance.stop_criterion.reset();
    }
    else
    {
      switch (opts.stopping_rule)
      {
        case StoppingRule::sn_rell:
          instance.stop_criterion.reset(
            new NoiseSamplingTest(instance.parted_msa,
                                  ParallelContext::num_groups(),
                                  ParallelContext::num_threads(),
                                  true,
                                  opts.random_seed));
          break;

        case StoppingRule::sn_normal:
          instance.stop_criterion.reset(
            new NoiseSamplingTest(instance.parted_msa,
                                  ParallelContext::num_groups(),
                                  ParallelContext::num_threads(),
                                  false,
                                  opts.random_seed));
          break;

        case StoppingRule::kh:
          instance.stop_criterion.reset(
            new KHStoppingTest(instance.parted_msa,
                               ParallelContext::num_groups(),
                               ParallelContext::num_threads(),
                               false,
                               opts.random_seed,
                               opts.lh_epsilon));
          break;

        case StoppingRule::kh_mult:
          instance.stop_criterion.reset(
            new KHStoppingTest(instance.parted_msa,
                               ParallelContext::num_groups(),
                               ParallelContext::num_threads(),
                               true,
                               opts.random_seed,
                               opts.lh_epsilon));
          break;

        default:
          break;
      }
    }
  } else {
    /* No stopping rule -> clear stopping criterion object */
    instance.stop_criterion.reset();
  }
}

void autoselect_models(RaxmlInstance& instance, CheckpointManager &cm)
{
  const auto& opts = instance.opts;
  if (!opts.auto_model())
    return;

  // for now, use first parsimony tree unless user/random tree is explicitly provided
  size_t tree_num = 0;
  std::string tree_type = "parsimony";
  if (instance.opts.start_trees.count(StartingTree::parsimony))
  {
    /* random trees come before parsimony in start_trees -> set offset */
    if (instance.opts.start_trees.count(StartingTree::random))
      tree_num = instance.opts.start_trees.at(StartingTree::random);
  }
  else if (instance.opts.start_trees.count(StartingTree::user))
  {
    tree_type = "user";
  }
  else if (instance.opts.start_trees.count(StartingTree::random))
  {
    tree_type = "random";
  }
  else
  {
    /* no starting trees -> use a first tree from pars_trees, generate if needed */
    if (instance.pars_trees.empty())
    {
      auto tree = generate_tree(instance, StartingTree::parsimony, (unsigned int)  rand());
      instance.pars_trees.emplace_back(std::move(tree));
    }
  }

  assert(instance.start_trees.size() > tree_num || instance.pars_trees.size() > tree_num);
  const auto &tree = instance.start_trees.empty() ? instance.pars_trees.at(tree_num) : instance.start_trees.at(tree_num);

  const PartitionedMSA &msa = *instance.parted_msa.get();

  instance.model_test.reset(new ModelTest(opts, msa, tree, instance.tip_msa_idmap, cm));

  if (!instance.num_threads_modeltest)
  {
    instance.num_threads_modeltest = std::min(opts.num_threads_max,
                                              instance.model_test->recommended_thread_count());
  }
  assert(instance.num_threads_modeltest > 0);

  LOG_INFO << "\nStarting model selection with " << tree_type << " starting tree using "
#ifdef _RAXML_MPI
           << ParallelContext::num_ranks() << " ranks x "
#endif
           << instance.num_threads_modeltest << " threads" << endl << endl;

  auto modeltest_thread_main = std::bind(thread_infer_model, std::ref(instance), std::ref(cm));
  ParallelContext::init_pthreads_custom(instance.opts, modeltest_thread_main,
                                        instance.num_threads_modeltest, instance.num_threads_modeltest);
  modeltest_thread_main();
  ParallelContext::finalize_threads();

  LOG_INFO << "Model selection time: " << FMT_PREC3(global_timer().elapsed_seconds()) << " seconds\n\n";

  /* save updated RBA with best-fit model */
  write_binary_msa_file(instance, true);
}

unsigned int read_newick_trees_custom(SplitsTree& ref_tree, const std::string& fname,
                                      const std::string& tree_kind, bool extract_splits,
                                      bool require_binary, bool require_complete,
                                      std::function<bool(const Tree&)> process_tree)
{
  NameIdMap ref_tip_ids;
  unsigned int bs_num = 0;

  if (!sysutil_file_exists(fname))
    throw runtime_error("File not found: " + fname);

  NewickStream boots(fname, std::ios::in);
  auto tree_kind_cap = tree_kind;
  tree_kind_cap[0] = toupper(tree_kind_cap[0]);

  LOG_INFO << "Reading " << tree_kind << " trees from file: " << fname << endl;

  while (boots.peek() != EOF)
  {
    Tree tree;
    boots >> tree;

    if (!bs_num)
    {
      if (ref_tree.empty())
        ref_tree = SplitsTree(tree);
      ref_tip_ids = ref_tree.tip_ids();
    }

    assert(!ref_tip_ids.empty());

    if (require_complete && tree.num_tips() != ref_tree.num_tips())
    {
      throw runtime_error(tree_kind_cap + " tree #" + to_string(bs_num+1) +
                          " contains wrong number of tips: " + to_string(tree.num_tips()) +
                          " (expected: " + to_string(ref_tree.num_tips()) + ")");
    }

    if (require_binary && !tree.binary())
    {
      LOG_DEBUG << "REF #branches: " << ref_tree.num_branches()
                << ", BS #branches: " << tree.num_branches() << endl;
      throw runtime_error(tree_kind_cap + " tree #" + to_string(bs_num+1) +
                          " contains multifurcations!");
    }

    try
    {
      if (require_complete)
        tree.reset_tip_ids(ref_tip_ids);
    }
    catch (out_of_range& e)
    {
      throw runtime_error(tree_kind_cap + " tree #" + to_string(bs_num+1) +
                          " contains incompatible taxon name(s)!");
    }
    catch (invalid_argument& e)
    {
      throw runtime_error(tree_kind_cap + " tree #" + to_string(bs_num+1) +
                          " has wrong number of tips: " + to_string(tree.num_tips()));
    }

    process_tree(tree);
    if (extract_splits)
    {
      assert(!ref_tree.empty());
      ref_tree.add_replicate_tree(tree);
    }
    bs_num++;
  }

  LOG_INFO << "Loaded " << bs_num << " trees with "
           << ref_tree.num_tips() << " taxa." << endl << endl;

  return bs_num;
}

TreeTopologyList read_newick_trees(SplitsTree& ref_tree, const std::string& fname,
                                   const std::string& tree_kind,
                                   bool extract_splits = false, bool require_binary = true,
                                   bool require_complete = true)
{
  TreeTopologyList trees;

  auto add_topology_to_list = [&trees](const Tree& tree) -> bool
      { trees.push_back(tree.topology()); return true; };

  read_newick_trees_custom(ref_tree, fname, tree_kind, extract_splits, require_binary,
                           require_complete, add_topology_to_list);

  return trees;
}

unsigned int read_newick_trees_to_list(TreeList& tree_list, SplitsTree& ref_tree, const std::string& fname,
                                   const std::string& tree_kind,
                                   bool extract_splits = false, bool require_binary = true,
                                   bool require_complete = true)
{
  auto add_tree_to_list = [&tree_list](const Tree& tree) -> bool
      { tree_list.push_back(tree); return true; };

  return read_newick_trees_custom(ref_tree, fname, tree_kind, extract_splits, require_binary,
                                  require_complete, add_tree_to_list);
}

TreeTopologyList read_bootstrap_trees(const RaxmlInstance& instance, SplitsTree& ref_tree,
                                      bool extract_splits = false, bool require_binary = true)
{
  auto bs_trees = read_newick_trees(ref_tree, instance.opts.bootstrap_trees_file(),
                                    "bootstrap", extract_splits, require_binary);

  if (bs_trees.size() < 2)
  {
    throw runtime_error("You must provide a file with multiple bootstrap trees!");
  }

  return bs_trees;
}

void read_multiple_tree_files(RaxmlInstance& instance,
                              bool extract_splits = false, bool require_binary = true)
{
  const auto& opts = instance.opts;

  vector<string> fname_list;
  if (sysutil_file_exists(opts.tree_file))
    fname_list.push_back(opts.tree_file);
  else
    fname_list = split_string(opts.tree_file, ',');

  SplitsTree ref_tree;
  for (const auto& fname: fname_list)
  {
     read_newick_trees_to_list(instance.start_trees, ref_tree, fname, "input",
                               extract_splits, require_binary);
  }
}

void draw_bootstrap_support(RaxmlInstance& instance, Tree& ref_tree,
                            const TreeTopologyList& bs_trees, const SplitsTree& bs_splits,
                            bool require_binary = false)
{
  reroot_tree_with_outgroup(instance.opts, ref_tree, false);

  for (auto metric: instance.opts.bs_metrics)
  {
      shared_ptr<SupportTree> sup_tree;
      bool support_in_pct = false;
      bool add_replicate_trees = false;
      bool require_complete = true;

      if (metric == BranchSupportMetric::fbp || metric == BranchSupportMetric::rbs)
      {
        sup_tree = make_shared<BootstrapTree>(ref_tree);
        add_replicate_trees = true;
        support_in_pct = true;
      }
      else if (metric == BranchSupportMetric::tbe)
      {
        sup_tree = make_shared<TransferBootstrapTree>(ref_tree, instance.opts.tbe_naive);
        add_replicate_trees = true;
        support_in_pct = false;
//        support_in_pct = true;
      }
      else if (metric == BranchSupportMetric::ebg)
      {
        sup_tree = make_shared<EbgSupportTree>(ref_tree, instance.pars_trees,
                                               instance.bs_start_trees);
        support_in_pct = true;
      }
      else if (metric == BranchSupportMetric::ps)
      {
        sup_tree = make_shared<BootstrapTree>(ref_tree);
        for (const auto& tree: instance.pars_trees)
        {
          sup_tree->add_replicate_tree(tree);
        }
        support_in_pct = true;
      }
      else if (metric == BranchSupportMetric::pbs)
      {
        sup_tree = make_shared<BootstrapTree>(ref_tree);
        for (const auto& tree: instance.bs_start_trees)
        {
          sup_tree->add_replicate_tree(tree);
        }
        support_in_pct = true;
      }
      else if (metric == BranchSupportMetric::sh_alrt)
      {
        sup_tree = make_shared<ShSupportTree>(ref_tree, instance.sh_support_values);
        support_in_pct = true;
      }
      else if (metric == BranchSupportMetric::ic1)
      {
        sup_tree = make_shared<IcSupportTree>(ref_tree, false);
        add_replicate_trees = true;
        support_in_pct = false;
      }
      else if (metric == BranchSupportMetric::ica)
      {
        sup_tree = make_shared<IcSupportTree>(ref_tree, true);
        add_replicate_trees = true;
        support_in_pct = false;
      }
      else if (metric == BranchSupportMetric::tcf)
      {
        sup_tree = make_shared<TCFSupportTree>(ref_tree);
        add_replicate_trees = true;
        support_in_pct = true;
        require_complete = false;
      }
      else
        assert(0);

      assert(sup_tree);

      if (add_replicate_trees)
      {
        /* do we have pre-extractred replicate splits? */
        if (!bs_splits.empty())
        {
          assert(metric != BranchSupportMetric::tbe);
          assert(metric != BranchSupportMetric::tcf);
          sup_tree->add_splits(bs_splits);
        }
        else if (!bs_trees.empty())
        {
          Tree tree = ref_tree;
          for (auto& bs: bs_trees)
          {
            tree.topology(bs);
            sup_tree->add_replicate_tree(tree);
          }
        }
        else
        {
          assert(instance.opts.use_tree_streaming);

          size_t treenum = 0;
          auto add_replicate_tree = [&sup_tree,&treenum](const Tree& tree) -> bool
              {
                ++treenum;
                LOG_DEBUG << "Loaded tree # " << treenum << " with " << tree.num_tips() <<  " taxa" << endl;
                try
                {
                  sup_tree->add_replicate_tree(tree);
                }
                catch(SupportTreeException& e)
                {
                  throw runtime_error(string("Error in replicate tree # ") + to_string(treenum) +
                      (e.what() ? ":\n" + string(e.what()) : ""));
                }
                return true;
              };

          read_newick_trees_custom(*sup_tree, instance.opts.bootstrap_trees_file(), "replicate",
                                   false, require_binary, require_complete, add_replicate_tree);
        }
      }
      sup_tree->draw_support(support_in_pct);

//      corax_utree_show_ascii(&sup_tree->pll_utree_root(), CORAX_UTREE_SHOW_LABEL);

      instance.support_trees[metric] = sup_tree;
  }
}

void draw_bootstrap_support(RaxmlInstance& instance, Tree& ref_tree,
                            const TreeTopologyList& bs_trees)
{
  SupportTree bs_splits;
  draw_bootstrap_support(instance, ref_tree, bs_trees, bs_splits);
}

void draw_bootstrap_support(RaxmlInstance& instance, Tree& ref_tree,
                            const SplitsTree& bs_splits)
{
  draw_bootstrap_support(instance, ref_tree, TreeTopologyList(), bs_splits);
}

void draw_bootstrap_support(RaxmlInstance& instance, Tree& ref_tree,
                            bool require_binary)
{
  draw_bootstrap_support(instance, ref_tree, TreeTopologyList(), SplitsTree(), require_binary);
}


bool check_bootstop(const RaxmlInstance& instance, const TreeTopologyList& bs_trees,
                    bool print = false)
{
  if (!instance.bootstop_checker)
    return false;

  const auto& opts       = instance.opts;
  auto& bootstop_checker = instance.bootstop_checker;

  if (!bootstop_checker->max_bs_trees())
    bootstop_checker->max_bs_trees(bs_trees.size());

  if (print)
  {
    LOG_INFO << "Performing bootstrap convergence assessment using autoMRE stop_criterion"
             << endl << endl;

    // # Trees     Avg WRF in %    # Perms: wrf <= 2.00 %
    LOG_INFO << " # trees       "
             << " avg WRF      "
             << " avg WRF in %      "
             << " # perms: wrf <= " << setprecision(2) << opts.bootstop_cutoff * 100 << " %    "
             << " converged?  " << endl;
  }

  assert(!instance.random_tree.empty());

  Tree bs_tree = instance.random_tree;
  size_t bs_num = 0;
  bool converged = false;
  for (auto& it: bs_trees)
  {
    bs_tree.topology(it);

    bootstop_checker->add_bootstrap_tree(bs_tree);

    bs_num++;

    if (bs_num % opts.bootstop_interval == 0 || bs_num == bs_trees.size())
    {
      converged = bootstop_checker->converged((unsigned int) rand());

      if (print)
      {
        LOG_INFO << setw(8) << bs_num << " "
                 << setw(14) << setprecision(3) << bootstop_checker->avg_wrf() << "   "
                 << setw(16) << setprecision(3) << bootstop_checker->avg_pct() << "   "
                 << setw(26) << bootstop_checker->num_better() << "        "
                 << (converged ? "YES" : "NO") << endl;
      }

      if (converged)
        break;
    }
  }

  if (print)
  {
    LOG_INFO << "Bootstopping test " << (converged ? "converged" : "did not converge")
             << " after " <<  bootstop_checker->num_bs_trees() << " trees" << endl << endl;
  }

  return converged;
}


void command_bootstop(RaxmlInstance& instance)
{
  SplitsTree ref_tree;
  auto bs_trees = read_bootstrap_trees(instance, ref_tree);
  instance.random_tree = Tree(ref_tree);
  check_bootstop(instance, bs_trees, true);
}

void command_support(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;
  SplitsTree ref_tree;
  TreeTopologyList bs_trees;

  /* some metrics require binary replicate trees, others can handle multifurcations */
  // TODO check whether this is a hard requirement or just implementation detail
  bool require_binary = opts.bs_metrics.count(BranchSupportMetric::ic1) ||
                        opts.bs_metrics.count(BranchSupportMetric::ica) ||
                        opts.bs_metrics.count(BranchSupportMetric::tcf) ||
                        (opts.bs_metrics.count(BranchSupportMetric::tbe) && !opts.tbe_naive);

  assert(!opts.start_trees.empty());

  auto st_tree_type = opts.start_trees.cbegin()->first;
  if (st_tree_type == StartingTree::user)
  {
    LOG_INFO << "Reading reference tree from file: " << opts.tree_file << endl;

    if (!sysutil_file_exists(opts.tree_file))
      throw runtime_error("File not found: " + opts.tree_file);

    NewickStream refs(opts.tree_file, std::ios::in);
    refs >> ref_tree;

    LOG_INFO << "Reference tree size: " << to_string(ref_tree.num_tips()) << endl << endl;

    /* In streaming mode, we will read bootstrap trees one-by-one later. */
    if (opts.use_tree_streaming)
      draw_bootstrap_support(instance, ref_tree, require_binary);
    else
    {
      /* Otherwise: read all bootstrap trees from a Newick file now. */
      bs_trees = read_bootstrap_trees(instance, ref_tree, true, require_binary);
      draw_bootstrap_support(instance, ref_tree, ref_tree);
    }
  }
  else if (st_tree_type == StartingTree::consensus)
  {
    /* read all bootstrap trees from a Newick file */
    bs_trees = read_bootstrap_trees(instance, ref_tree, true, require_binary);

    /* build consesus tree */
    ConsensusTree cons_tree(ref_tree, opts.consense_cutoff);
    cons_tree.compute_support();
    cons_tree.reset_brlens();
    cons_tree.reset_tip_ids(ref_tree.tip_ids());

    /* map support on the consesus tree */
    draw_bootstrap_support(instance, cons_tree, ref_tree);
  }

//  corax_utree_show_ascii(&ref_tree.pll_utree_root(), CORAX_UTREE_SHOW_LABEL);

  check_bootstop(instance, bs_trees, true);
}

void command_rfdist(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;

  if (opts.start_trees.count(StartingTree::random) +
      opts.start_trees.count(StartingTree::parsimony) > 0)
  {
    /* generate random/parsimony trees -> we need an MSA for this */
    assert(!opts.msa_file.empty());
    load_parted_msa(instance);
    build_start_trees(instance);
  }
  else
  {
    /* load trees from Newick file(s) */
    read_multiple_tree_files(instance, false, false);
  }

  if (instance.start_trees.size() < 2)
    throw runtime_error("Cannot compute RF distances since tree file contains fewer than 2 trees!");

  instance.dist_calculator.reset(new RFDistCalculator(instance.start_trees));
}

void command_consense(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;

  /* load trees from Newick file(s) */
  read_multiple_tree_files(instance);

  if (instance.start_trees.size() < 2)
    throw runtime_error("Cannot consensus tree since tree file contains fewer than 2 trees!");

  instance.consens_tree.reset(new ConsensusTree(instance.start_trees, opts.consense_cutoff));
  if (instance.consens_tree)
    instance.consens_tree->draw_support();
  else
    runtime_error("Cannot create consensus tree!");
}

void command_bsmsa(RaxmlInstance& instance, const CheckpointFile& checkp)
{
  load_parted_msa(instance);
  generate_bootstraps(instance, checkp);
}

void au_test_thread_main(RaxmlInstance& instance, AuTest& tester) {
  const auto& worker = instance.get_worker();

  /* get partitions assigned to the current thread */
  // TODO: if the partition assignment is weird, we need to communicate that to the AU test instance
  // auto const& part_assign = instance.proc_part_assign.at(ParallelContext::local_proc_id());

  /* get first tree of the contiguous tree assignment */
  const auto slice_start = *worker.start_trees.begin();

  tester.run_bootstrap(worker.start_trees.size(), slice_start);
  ParallelContext::barrier();
}

void command_au_test(RaxmlInstance& instance)
{
  const auto& opts = instance.opts;

  if (instance.start_trees.size() < 2)
    throw runtime_error("Cannot perform AU test on fewer than 2 trees!");

  // create a new custom assignment of trees to threads with a load balancer that
  // creates contiguous slices (which is advantageous for the AU test)
  autotune_threads(instance);
  ContiguousCoarseLoadBalancer au_test_balancer;
  CoarseAssignment tree_ids(instance.start_trees.size());
  std::iota(tree_ids.begin(), tree_ids.end(), 0);
  const CoarseAssignmentList assignment = au_test_balancer.get_all_assignments(tree_ids, opts.num_workers);

  // tell the workers about the new assignment
  for (auto &wrk : instance.workers) {
    wrk.start_trees = assignment.at(wrk.worker_id);
  }

  LOG_INFO_TS << "Performing AU test on " << instance.start_trees.size() << " trees" << endl;

  instance.au_test->allocate_test_statistics();

  // start workers
  ParallelContext::init_pthreads(opts, std::bind(au_test_thread_main,
                                                 std::ref(instance),
                                                 std::ref(*instance.au_test)));
  au_test_thread_main(instance, *instance.au_test);
  ParallelContext::finalize_threads();

  // master computes AU values
  instance.au_test->finalize_test_statistics();
  instance.au_test->calculate_p_values();

  LOG_INFO_TS << "AU Test finished" << endl;
}

void check_terrace(const RaxmlInstance& instance, const Tree& tree)
{
#ifdef _RAXML_TERRAPHAST
  const auto& parted_msa = *instance.parted_msa;

  if (parted_msa.part_count() > 1 && instance.opts.brlen_linkage == CORAX_BRLEN_UNLINKED)
  {
    try
    {
      TerraceWrapper terrace_wrapper(parted_msa, tree);
      auto terrace_size = terrace_wrapper.terrace_size();
      if (terrace_size > 1)
      {
        LOG_WARN << "WARNING: Best-found ML tree lies on a terrace of size: "
                 << terrace_size << endl << endl;

        if (!instance.opts.terrace_file().empty())
        {
          ofstream fs(instance.opts.terrace_file());
          terrace_wrapper.print_terrace_compressed(fs);
          LOG_INFO << "Tree terrace (in compressed Newick format) was saved to: "
              << sysutil_realpath(instance.opts.terrace_file()) << endl;

          if (terrace_size <= instance.opts.terrace_maxsize)
          {
            auto nwk_fname = instance.opts.terrace_file() + "Newick";
            ofstream fsn(nwk_fname);
            terrace_wrapper.print_terrace_newick(fsn);
            LOG_INFO << "Tree terrace (in multi-line Newick format) was saved to: "
                << sysutil_realpath(nwk_fname) << endl;
          }

          LOG_INFO << endl;
        }
      }
      else
      {
        LOG_INFO << "NOTE: Tree does not lie on a phylogenetic terrace." << endl << endl;
      }
    }
    catch (terraces::no_usable_root_error& e)
    {
      if (instance.opts.command == Command::terrace)
      {
        LOG_ERROR << "ERROR: Cannot check for phylogenetic terraces "
            "since no comprehensive taxon is found." << endl << endl;
      }
      else
      {
        LOG_VERB << "NOTE: Cannot check for phylogenetic terraces "
            "since no comprehensive taxon is found." << endl << endl;
      }
    }
    catch (std::runtime_error& e)
    {
      LOG_ERROR << "ERROR: Unexpected terraphast error: " << e.what() << endl << endl;
    }
  }
#else
  RAXML_UNUSED(instance);
  RAXML_UNUSED(tree);
#endif
}

void save_ml_trees(const RaxmlInstance& instance, const CheckpointFile& checkp)
{
  NewickStream nw(instance.opts.ml_trees_file(), std::ios::out);
  for (auto& topol: checkp.ml_trees)
  {
    Tree ml_tree = checkp.tree();
    ml_tree.topology(topol.second.second);
    postprocess_tree(instance, ml_tree);
    nw << ml_tree;
  }
}

void print_ic_scores(const RaxmlInstance& instance, double loglh)
{
  const auto& parted_msa = *instance.parted_msa;

  size_t free_params = total_free_params(instance);
  size_t sample_size = parted_msa.total_sites();

  ICScoreCalculator ic_calc(free_params, sample_size);
  auto ic_scores = ic_calc.all(loglh);

  LOG_INFO << "AIC score: " << ic_scores[InformationCriterion::aic] << " / ";
  LOG_INFO << "AICc score: " << ic_scores[InformationCriterion::aicc] << " / ";
  LOG_INFO << "BIC score: " << ic_scores[InformationCriterion::bic] << endl;
  LOG_INFO << "Free parameters (model + branch lengths): " << free_params << endl << endl;

  if (free_params >= sample_size)
  {
    LOG_WARN << "WARNING: Number of free parameters (K=" << free_params << ") "
             << "is larger than alignment size (n=" << sample_size << ").\n"
             << "         This might lead to overfitting and compromise tree inference results!\n"
            << endl << endl;
  }
}

void print_final_output(const RaxmlInstance& instance, const CheckpointFile& checkp)
{
  auto const& opts = instance.opts;
  const auto& parted_msa = *instance.parted_msa;

  if (opts.command == Command::search || opts.command == Command::all ||
      opts.command == Command::evaluate || opts.command == Command::sitelh ||
      opts.command == Command::ancestral || instance.opts.command == Command::mutmap)
  {
    auto model_log_lvl = parted_msa.part_count() > 1 ? LogLevel::verbose : LogLevel::info;
    const auto& ml_models = instance.ml_tree.models;

    assert(ml_models.size() == parted_msa.part_count());

    RAXML_LOG(model_log_lvl) << "Optimized model parameters:" << endl;

    for (size_t p = 0; p < parted_msa.part_count(); ++p)
    {
      RAXML_LOG(model_log_lvl) << "\n   Partition " << p << ": " <<
          parted_msa.part_info(p).name().c_str() << endl;
      RAXML_LOG(model_log_lvl) << ml_models.at(p);
    }

    RAXML_LOG(model_log_lvl) << endl;
  }

  if (opts.command == Command::search || opts.command == Command::all ||
      opts.command == Command::evaluate || opts.command == Command::sitelh)
  {
    auto best_loglh = instance.ml_tree.loglh;

    LOG_INFO << endl;
    LOG_RESULT << "Final LogLikelihood: " << FMT_LH(best_loglh) << endl;
    LOG_INFO << endl;

    print_ic_scores(instance, best_loglh);

    Tree best_tree = instance.ml_tree.tree;
    Tree collapsed_tree = best_tree;

    check_terrace(instance, best_tree);

    postprocess_tree(instance, best_tree);

    // NOTE: collapse branches on full (with dups) but UNROOTED tree
    regraft_duplicate_seqs(instance, collapsed_tree);
    collapsed_tree.collapse_short_branches(opts.brlen_min);
    if (!collapsed_tree.binary())
    {
      postprocess_tree(instance, collapsed_tree);

      auto collapsed_count = best_tree.num_branches() - collapsed_tree.num_branches();
      LOG_WARN << "WARNING: Best ML tree contains " << collapsed_count << " near-zero branches!"
               << endl << endl;

      if (!opts.best_tree_collapsed_file().empty())
      {
        NewickStream nw_result(opts.best_tree_collapsed_file());
        nw_result << collapsed_tree;

        LOG_INFO << "Best ML tree with collapsed near-zero branches saved to: " <<
            sysutil_realpath(opts.best_tree_collapsed_file()) << endl;
      }
    }

//    pll_utree_show_ascii(&best_tree.pll_utree_root(),
//                         PLL_UTREE_SHOW_LABEL | PLL_UTREE_SHOW_BRANCH_LENGTH | PLL_UTREE_SHOW_CLV_INDEX );
//    printf("\n\n");

    if (!opts.best_tree_file().empty())
    {
      NewickStream nw_result(opts.best_tree_file());
      nw_result << best_tree;

      LOG_INFO << "Best ML tree saved to: " << sysutil_realpath(opts.best_tree_file()) << endl;
    }

    if (opts.brlen_linkage == CORAX_BRLEN_UNLINKED && !opts.partition_trees_file().empty())
    {
      NewickStream nw_result(opts.partition_trees_file());

      for (size_t p = 0; p < parted_msa.part_count(); ++p)
      {
        best_tree.apply_partition_brlens(p);
        nw_result << best_tree;
      }

      LOG_INFO << "Best per-partition ML trees saved to: " <<
          sysutil_realpath(opts.partition_trees_file()) << endl;
    }

    if (checkp.ml_trees.size() > 1 && !opts.ml_trees_file().empty())
    {
      save_ml_trees(instance, checkp);

      LOG_INFO << "All ML trees saved to: " << sysutil_realpath(opts.ml_trees_file()) << endl;
    }
  }

  if (opts.command == Command::all || opts.command == Command::support ||
      (opts.command == Command::bootstrap && !instance.start_trees.empty()))
  {
    assert(!instance.support_trees.empty());

    for (const auto& it: instance.support_trees)
    {
      postprocess_tree(instance, *it.second);

      auto sup_file = opts.support_tree_file(it.first);
      if (!sup_file.empty())
      {
        NewickStream nw(sup_file, std::ios::out);
//        nw.brlens(false);
        nw << *it.second;

        std::string metric_name = "";
        if (it.first == BranchSupportMetric::fbp)
          metric_name = "Felsenstein bootstrap (FBP)";
        else if (it.first == BranchSupportMetric::rbs)
          metric_name = "Rapid bootstrap (RBS)";
        else if (it.first == BranchSupportMetric::tbe)
          metric_name = "Transfer bootstrap (TBE)";
        else if (it.first == BranchSupportMetric::sh_alrt)
          metric_name = "SH-like aLRT (SH)";
        else if (it.first == BranchSupportMetric::ic1)
          metric_name = "Internode certainty (IC)";
        else if (it.first == BranchSupportMetric::ica)
          metric_name = "Internode certainty All (ICA)";
        else if (it.first == BranchSupportMetric::tcf)
          metric_name = "Tree concordance factor (TCF)";

        if (opts.bayesian_bootstrap && opts.command != Command::support &&
            (it.first == BranchSupportMetric::fbp || it.first == BranchSupportMetric::rbs ||
             it.first == BranchSupportMetric::tbe || it.first == BranchSupportMetric::tcf))
          metric_name = "Bayesian " + metric_name;

        if (it.first == BranchSupportMetric::ic1 || it.first == BranchSupportMetric::ica)
        {
          string tc_name = it.first == BranchSupportMetric::ic1 ?
              "(TC)" :  "incl. all conflicting splits (TCA)";
          auto& supports = it.second->support();
          auto total_support = std::accumulate(supports.cbegin(), supports.cend(), 0.);
          auto rel_support = total_support / (it.second->num_tips() - 3);
          LOG_RESULT << endl << "Absolute tree certainty " << tc_name << " for this tree: "
                     << total_support << endl;
          LOG_RESULT << "Relative tree certainty " << tc_name << " for this tree: "
                     << rel_support << endl << endl;
        }

        LOG_INFO << "Best ML tree with " << metric_name << " support values saved to: " <<
            sysutil_realpath(sup_file) << endl;
      }
    }
  }

  if (opts.command == Command::consense)
  {
    assert(instance.consens_tree);

    auto cons_file = opts.cons_tree_file();
    if (!cons_file.empty())
    {
      NewickStream nw(cons_file, std::ios::out);
      nw.brlens(false);
      nw << *instance.consens_tree;

      LOG_INFO << opts.consense_type_name() << " consensus tree saved to: " <<
          sysutil_realpath(cons_file) << endl;
    }
  }

  if (opts.command == Command::search || opts.command == Command::all ||
      opts.command == Command::evaluate || opts.command == Command::sitelh)
  {
    if (!opts.best_model_file().empty())
    {
      RaxmlPartitionStream model_stream(opts.best_model_file(), true);
      model_stream.print_model_params(true);
      model_stream << fixed << setprecision(logger().precision(LogElement::model));
      model_stream << parted_msa;

      LOG_INFO << "Optimized model saved to: " << sysutil_realpath(opts.best_model_file()) << endl;
    }
  }

  if (opts.command == Command::bootstrap || opts.command == Command::all)
  {
    size_t bs_trees_written = 0;
    if (!opts.bootstrap_trees_file().empty())
    {
  //    NewickStream nw(opts.bootstrap_trees_file(), std::ios::out | std::ios::app);
      NewickStream nw(opts.bootstrap_trees_file(), std::ios::out);

      if (!checkp.bs_trees.empty())
      {
        for (auto& topol: checkp.bs_trees)
        {
          Tree bs_tree = checkp.tree();
          bs_tree.topology(topol.second.second);
          postprocess_tree(instance, bs_tree);
          nw << bs_tree;
          ++bs_trees_written;
        }
      }
      else if (opts.bs_metrics.count(BranchSupportMetric::pbs) && !instance.bs_start_trees.empty())
      {
        for (auto& bs_tree: instance.bs_start_trees)
        {
          nw << bs_tree;
          ++bs_trees_written;
        }
      }
      else if (opts.bs_metrics.count(BranchSupportMetric::ps) && !instance.pars_trees.empty())
      {
        for (auto& bs_tree: instance.pars_trees)
        {
          nw << bs_tree;
          ++bs_trees_written;
        }
      }

      if (bs_trees_written > 0)
        LOG_INFO << "Bootstrap trees saved to: " << sysutil_realpath(opts.bootstrap_trees_file()) << endl;
      else
        sysutil_file_remove(opts.bootstrap_trees_file());
    }
  }

  if (opts.command == Command::bsmsa || opts.write_bs_msa)
  {
    if (!opts.bootstrap_msa_file(1).empty() && !opts.bayesian_bootstrap)
    {
      PartitionedMSAView bs_msa_view(instance.parted_msa);

      bool print_part_file = instance.parted_msa->part_count() > 1;

      // Figure out how many bs msa to write out, max
      auto max_bs_trees = opts.write_bs_msa ? checkp.bs_trees.size() : opts.num_bootstraps;

      size_t bsnum = 0;
      for (const auto& bsrep: instance.bs_reps)
      {
        bsnum++;
        PhylipStream ps(opts.bootstrap_msa_file(bsnum));

        bs_msa_view.pattern_weights(bsrep.uint_site_weights);
        ps << bs_msa_view;

        // We've reached max number of bootstrap msa to write out
        if (bsnum >= max_bs_trees)
          break;
      }

      LOG_INFO << "Bootstrap replicate MSAs saved to: "
               << sysutil_realpath(opts.bootstrap_msa_file(1))
               << "  ... " << endl
               << "                                   "
               << sysutil_realpath(opts.bootstrap_msa_file(max_bs_trees)) << endl;

      if (print_part_file)
      {
        RaxmlPartitionStream ps(opts.bootstrap_partition_file(), ios::out);

        ps << bs_msa_view;

        LOG_INFO << endl;
        LOG_INFO << "Partition file for (all) bootstrap replicate MSAs saved to: "
                 << sysutil_realpath(opts.bootstrap_partition_file()) << endl << endl;

        LOG_INFO << "IMPORTANT: You MUST use the aforementioned adjusted partitioned file" << endl
                 << "           when running tree searches on bootstrap replicate MSAs!" << endl;
      }
    }
  }

  if (opts.command == Command::rfdist)
  {
    assert(instance.dist_calculator);

    const auto& rfcalc = *instance.dist_calculator;

    LOG_RESULT << "Average absolute RF distance in this tree set: " << rfcalc.avg_rf() << endl;
    LOG_RESULT << "Average relative RF distance in this tree set: " << rfcalc.avg_rrf() << endl;
    LOG_RESULT << "Number of unique topologies in this tree set: "  << rfcalc.num_uniq_trees() << endl;

    if (!opts.rfdist_file().empty())
    {
      fstream fs(opts.rfdist_file(), ios::out);
      fs << rfcalc;

      LOG_INFO << "\nPairwise RF distances saved to: " << sysutil_realpath(opts.rfdist_file()) << endl;
    }
  }

  if (opts.command == Command::autest)
  {
    assert(instance.au_test->is_finished());

    if (!opts.stat_tests_file().empty())
    {
      FileIOStream fs(opts.stat_tests_file(), ios::out);
      fs.precision(logger().precision(LogElement::other));

      assert(instance.au_test->get_p_values().size() == instance.start_trees.size());

      fs << *instance.au_test;

      LOG_INFO << "\nAU test results saved to: " << sysutil_realpath(opts.stat_tests_file()) << endl;
    }

    if (!opts.plausible_trees_file().empty())
    {
      NewickStream nw(instance.opts.plausible_trees_file(), std::ios::out);

      assert(checkp.ml_trees.size() == instance.start_trees.size());

      unsigned int pl_count = 0;
      for (unsigned int tree_num = 0; tree_num < instance.start_trees.size(); ++tree_num)
      {
        if (!instance.au_test->is_plausible(tree_num))
          continue;

        LOG_DEBUG << "Plausible tree #" << (tree_num+1) << " with p-value: "
                  << instance.au_test->p_value(tree_num) << endl;

        ++pl_count;

        Tree pl_tree = checkp.tree();
        pl_tree.topology(checkp.ml_trees.at(tree_num+1).second);
//        postprocess_tree(instance, ml_tree);
        nw << pl_tree;
      }

      LOG_INFO << "All plausible trees (" << pl_count << ") saved to: "
               << sysutil_realpath(opts.plausible_trees_file()) << endl;
    }
  }

  if (opts.command == Command::ancestral)
  {
    assert(instance.ancestral_states);

    if (!opts.asr_probs_file().empty())
    {
      AncestralProbStream as(opts.asr_probs_file());
      as.precision(logger().precision(LogElement::other));
      as << *instance.ancestral_states;

      LOG_INFO << "Marginal ancestral probabilities saved to: " << sysutil_realpath(opts.asr_probs_file()) << endl;
    }

    if (!opts.asr_states_file().empty())
    {
      AncestralStateStream as(opts.asr_states_file());
      as << *instance.ancestral_states;

      LOG_INFO << "Reconstructed ancestral sequences saved to: " << sysutil_realpath(opts.asr_states_file()) << endl;
    }

    if (!opts.asr_tree_file().empty())
    {
      NewickStream nw_result(opts.asr_tree_file());
      nw_result << *instance.ancestral_states;

      LOG_INFO << "Node-labeled tree saved to: " << sysutil_realpath(opts.asr_tree_file()) << endl;
    }
  }

  if (opts.command == Command::mutmap)
  {
    MutationMap mmap(*instance.ancestral_states, *instance.parted_msa);
    if (!opts.mut_maptree_file().empty())
    {
      NewickStream mts(opts.mut_maptree_file());
      mts << mmap;

      LOG_INFO << "Branch-labeled tree saved to: " << sysutil_realpath(opts.mut_maptree_file()) << endl;
    }

    if (!opts.mut_maplist_file().empty())
    {
      MutationMapListStream mls(opts.mut_maplist_file());
      mls << mmap;

      LOG_INFO << "Per-branch mutation list saved to: " << sysutil_realpath(opts.mut_maplist_file()) << endl;
    }
  }

  if (opts.command == Command::sitelh)
  {
    if (!opts.sitelh_file().empty())
    {
      fstream fs(opts.sitelh_file(), ios::out);

      assert(instance.persite_loglh.size() == opts.num_searches);

      fs << instance.persite_loglh.size() << " " << parted_msa.total_sites() << endl;

      fs << fixed << setprecision(logger().precision(LogElement::loglh));

      size_t tree_num = 1;
      for (auto& tree_slh: instance.persite_loglh)
      {
        fs << "tree" + to_string(tree_num++) + "   ";
        for (const auto& coord: parted_msa.full_to_parted_sitemap())
        {
          /* coord.first = partition, coord.second = site (pattern) within partition */
          auto lh = tree_slh[coord.first][coord.second];

          /* NB: loglh was already multiplied with pattern weight -> undo it */
          auto& w = parted_msa.part_info(coord.first).msa().weights();
          if (!w.empty())
            lh /= w[coord.second];
          fs << " " << lh;
        }
        fs << endl;
      }

      LOG_INFO << "Per-site LogLikelihoods saved to: " << sysutil_realpath(opts.sitelh_file()) << endl;
    }
  }

  if (opts.command == Command::modeltest)
  {
    if (!opts.modeltest_results_file().empty())
    {
      #ifdef _RAXML_JSON
        try
        {
          if (opts.modeltest_json_output)
            print_json(opts, instance.parted_msa.get(), checkp, instance.model_test.get(), instance.used_wh);
        }
        catch (exception& e)
        {
          LOG_ERROR << "ERROR: Failed to write JSON output: " << e.what() << endl << endl ;
        }
      #endif

      instance.model_test->print_results_to_file();

      if (sysutil_file_exists(opts.modeltest_results_file()))
        LOG_INFO << "Model testing results saved to: " << sysutil_realpath(opts.modeltest_results_file()) << endl;
    }
    if (!opts.modeltest_best_model_file().empty())
      LOG_INFO << "Best-fit model saved to: " << sysutil_realpath(opts.modeltest_best_model_file()) << endl;
    if (!opts.binary_msa_file().empty())
      LOG_INFO << "Binary MSA file saved to: " << sysutil_realpath(opts.binary_msa_file()) << endl;
  }

  if (opts.command == Command::pythia)
  {
    LOG_RESULT << *instance.msa_diff_predictor << endl;
  }

  if (!opts.log_file().empty())
    LOG_INFO << "\nExecution log saved to: " << sysutil_realpath(opts.log_file()) << endl;


  LOG_INFO << "\nAnalysis started: " << global_timer().start_time();
  LOG_INFO << " / finished: " << global_timer().current_time() << std::endl;
  LOG_INFO << "\nElapsed time: " << FMT_PREC3(global_timer().elapsed_seconds()) << " seconds";
  if (checkp.elapsed_seconds > 0.)
  {
    LOG_INFO << " (this run) / ";
    LOG_INFO << FMT_PREC3(checkp.elapsed_seconds + global_timer().elapsed_seconds()) <<
        " seconds (total with restarts)";
  }

  auto used_wh = instance.used_wh;
  if (used_wh > 0.1)
  {
    LOG_INFO << endl << endl;
    LOG_INFO << "Consumed energy: " << used_wh << " Wh";
    if (used_wh > 200.)
    {
      size_t km_car = (size_t) round(used_wh / 200.);
      size_t km_scooter = (size_t) round(used_wh / 40.);
      LOG_INFO << " (= " << km_car << " km in an electric car, or "
               << km_scooter << " km with an e-scooter!)";
    }
  }

  LOG_INFO << endl << endl;
}

void print_resources(const RaxmlInstance& instance)
{
  StaticResourceEstimator resEstimator(*instance.parted_msa, instance.opts);
  auto res = resEstimator.estimate();

  LOG_VERB << "* Per-taxon CLV size (elements)                : "
      << res.taxon_clv_size << endl;
  LOG_INFO << "* Estimated memory requirements                : " <<
      (size_t) (((float) res.total_mem_size) / (1024 * 1024) + 1) << " MB" << endl << endl;
  LOG_INFO << "* Recommended number of threads / MPI processes: "
           << res.num_threads_balanced << endl;
  LOG_VERB << "* Maximum     number of threads / MPI processes: "
           << res.num_threads_response << endl;
  LOG_VERB << "* Minimum     number of threads / MPI processes: "
           << res.num_threads_throughput << endl;

  LOG_INFO << endl << "Please note that numbers given above are rough estimates only. " << endl <<
      "Actual memory consumption and parallel performance on your system may differ!"
      << endl << endl;
}

void finalize_energy(RaxmlInstance& instance, const CheckpointFile& checkp)
{
  if (ParallelContext::node_master_rank())
  {
    instance.used_wh = global_energy_monitor.consumed_wh();
    instance.used_wh += checkp.consumed_wh;

    if (logger().log_level() >= LogLevel::debug && ParallelContext::num_nodes() > 1)
    {
      printf("Consumed energy at node %s: %.3lf Wh\n",
             ParallelContext::node_name().c_str(), instance.used_wh);
    }
  }
  else
    instance.used_wh = 0;

  ParallelContext::mpi_reduce(&instance.used_wh, 1, CORAX_REDUCE_SUM);
}

void init_parallel_buffers(const RaxmlInstance& instance)
{
  auto const& parted_msa = *instance.parted_msa;
  auto const& opts = instance.opts;


  size_t total_freerate_category_count = 0;
  if (instance.opts.free_rate_opt_method != FreerateOptMethod::LBFGSB)
  {
    for (const auto &part : parted_msa.part_list())
    {
      if (!part.model().param_estimated(CORAX_OPT_PARAM_FREE_RATES))
          continue;

      total_freerate_category_count += part.model().num_ratecats();
    }
  }

  // we need at least 2 doubles for each partition AND threads to perform parallel reduction,
  // and even more with FreeRates in EM mode ->  so resize the buffer accordingly
  auto doubles_per_thread_part = std::max(2UL, total_freerate_category_count);
  const size_t reduce_buffer_size = std::max<size_t>(1024u, doubles_per_thread_part * sizeof(double) *
                                     parted_msa.part_count() * ParallelContext::num_threads());

  size_t worker_buf_size = 0;
  if (ParallelContext::num_ranks() > 1)
  {
    auto model_size = BinaryStream::serialized_size(parted_msa.models());
    auto tree_size = BinaryStream::serialized_size(instance.random_tree.topology());

    // buffer needs enough space to store serialized model parameters
    worker_buf_size = model_size;

    // for coarse-grained, add extra space to store ML/BS trees sent from workers to master
    if (ParallelContext::num_groups() > 1)
    {
      // add 1 extra tree for load imbalance
      auto max_trees_per_worker = (opts.bootstop_interval / ParallelContext::num_groups() + 1) + 1;
      auto max_trees_per_rank = max_trees_per_worker * ParallelContext::num_local_groups();
      worker_buf_size +=  max_trees_per_rank * tree_size;
    }

    // add some reserve
    worker_buf_size *=  1.2;
  }

  LOG_INFO << "Parallel reduction/worker buffer size: " << reduce_buffer_size/1024 <<  " KB  / "
            <<  worker_buf_size/1024 << " KB\n\n";

  ParallelContext::resize_buffers(reduce_buffer_size, worker_buf_size);
}

void thread_infer_ml(RaxmlInstance& instance, CheckpointManager& cm)
{
  auto& worker = instance.get_worker();
  Checkpoint& checkp = cm.checkpoint();
  auto const& master_msa = *instance.parted_msa;
  auto const& opts = instance.opts;

  unique_ptr<TreeInfo> treeinfo;

  auto gather_ml_trees = [&instance, &cm](unsigned int& batch_id) -> void
    {
      if (instance.opts.coarse() && ParallelContext::num_ranks() > 1)
      {
        ParallelContext::global_barrier();

        if (ParallelContext::group_master_thread())
          cm.gather_ml_trees();

        ParallelContext::global_thread_barrier();
        batch_id++;
      }
    };

  /* get partitions assigned to the current thread */
  auto const& part_assign = instance.proc_part_assign.at(ParallelContext::local_proc_id());

  if (opts.command == Command::evaluate || opts.command == Command::sitelh ||
      opts.command == Command::ancestral || opts.command == Command::mutmap ||
      opts.command == Command::autest)
  {
    LOG_INFO << "\nEvaluating " << opts.num_searches <<
        " trees" << endl;
  }
  else if (instance.run_phase != RaxmlRunPhase::bootstrap)
  {
    LOG_INFO << "\nStarting ML tree search with " << opts.num_searches <<
        " distinct starting trees" << endl;
  }

  (instance.start_trees.size() > 1 ? LOG_RESULT : LOG_INFO) << endl;

  unsigned int batch_id = (instance.done_ml_trees.size() / opts.bootstop_interval) + 1;

  auto ckp_tree_index = instance.run_phase == RaxmlRunPhase::mlsearch ? checkp.tree_index : 0;
  ParallelContext::thread_barrier();
  for (auto start_tree_num: worker.start_trees)
  {
    assert(start_tree_num <= instance.start_trees.size());
    const auto& tree = instance.start_trees.at(start_tree_num-1);
    assert(!tree.empty());

    if (ckp_tree_index == start_tree_num)
    {
      // restore search state from checkpoint (tree + model params)
      treeinfo.reset(new TreeInfo(opts, checkp.tree, master_msa, instance.tip_msa_idmap,
                                  part_assign, instance.ext_site_weights));
      assign_models(*treeinfo, checkp);
    }
    else
    {
      if (ParallelContext::group_master_thread())
        checkp.tree_index = start_tree_num;
      treeinfo.reset(new TreeInfo(opts, tree, master_msa, instance.tip_msa_idmap,
                                  part_assign, instance.ext_site_weights));
    }
    treeinfo->set_topology_constraint(instance.constraint_tree);

    auto log_level = instance.start_trees.size() > 1 ? LogLevel::result : LogLevel::info;
    Optimizer optimizer(opts);

    if (instance.stop_criterion)
    {
      instance.stop_criterion->initialize_persite_lnl_vectors(treeinfo.get());
      instance.stop_criterion->set_thread_offset(treeinfo.get(), part_assign,
                                                 ParallelContext::local_proc_id());
      optimizer.set_stopping_criterion(instance.stop_criterion);
    }
    else
      optimizer.disable_stopping_rule();

    if (opts.command == Command::evaluate || opts.command == Command::sitelh ||
        opts.command == Command::ancestral || opts.command == Command::mutmap ||
        opts.command == Command::autest)
    { 
      // check if we have anything to optimize
      if (opts.optimize_brlen || opts.optimize_model)
      {
        LOG_INFO_TS << "Tree #" << start_tree_num <<
            ", initial LogLikelihood: " << FMT_LH(treeinfo->loglh()) << endl;
        LOG_PROGR << endl;
        optimizer.evaluate(*treeinfo, cm);
      }
      else
      {
        double loglh = treeinfo->loglh();
        if (ParallelContext::master_thread())
          cm.search_state().loglh = loglh;

        cm.update_and_write(*treeinfo);
      }

      LOG_PROGR << endl;
      LOG_WORKER_TS(log_level) << "Tree #" << start_tree_num <<
                           ", final logLikelihood: " << FMT_LH(checkp.loglh()) << endl;
      LOG_PROGR << endl;
    }
    else
    {
      optimizer.optimize_topology(*treeinfo, cm);

      LOG_PROGR << endl;
      LOG_WORKER_TS(log_level) << "ML tree search #" << start_tree_num <<
                          ", logLikelihood: " << FMT_LH(checkp.loglh()) << endl;
      LOG_PROGR << endl;
    }

    if (!instance.persite_loglh.empty())
    {
      assert(start_tree_num <= instance.persite_loglh.size());
      auto& tree_slh = instance.persite_loglh[start_tree_num-1];
      std::vector<double*> part_site_lh(master_msa.part_count(), nullptr);
      for (const auto& pa: part_assign)
        part_site_lh[pa.part_id] = tree_slh[pa.part_id].data() + pa.start;
      treeinfo->persite_loglh(part_site_lh);
    }

    cm.save_ml_tree();
    cm.reset_search_state();

    // coarse: collect ML trees from MPI workers
    if (start_tree_num > batch_id * opts.bootstop_interval)
      gather_ml_trees(batch_id);
  }

  gather_ml_trees(batch_id);

  if (opts.command == Command::ancestral || opts.command == Command::mutmap)
  {
    assert(!opts.use_pattern_compression);
    treeinfo->compute_ancestral(instance.ancestral_states, part_assign);
    ParallelContext::thread_barrier();
  }
}

void thread_infer_sh(RaxmlInstance& instance, CheckpointManager& cm)
{
  if (instance.opts.bayesian_bootstrap)
    throw runtime_error("Bayesian bootstrap not supported with SH-aLRT!");

  auto const& opts = instance.opts;
  auto const& master_msa = *instance.parted_msa;

  unique_ptr<TreeInfo> treeinfo;

  Optimizer optimizer(opts);

  ParallelContext::global_thread_barrier();

  const auto& part_assign = instance.proc_part_assign.at(ParallelContext::local_proc_id());
  MLTree best = cm.checkp_file().best_tree();

  treeinfo.reset(new TreeInfo(opts, best.tree, master_msa, instance.tip_msa_idmap,
                              part_assign));
  assign_models(*treeinfo, best.models);

  /* for sh-alrt, we have to make sure that topology is NNI-optimal */
  if (opts.topology_opt_method != TopologyOptMethod::nniRound)
  {
    treeinfo->set_topology_constraint(instance.constraint_tree);

    LOG_INFO_TS << "Final NNI optimization" << endl << endl;

    optimizer.optimize_topology_nni(*treeinfo, cm);
  }
  else
    treeinfo->loglh();;

  LOG_INFO << endl;
  LOG_INFO_TS << "Computing SH-aLRT supports with " << opts.num_sh_reps
              << " replicates" << endl;

  auto bsnum = instance.bs_reps.size();
  auto partnum = master_msa.part_count();
  sh_support_params sh_params(bsnum, partnum);
  sh_params.sh_epsilon = opts.sh_epsilon;
  sh_params.tolerance = opts.nni_tolerance;
  sh_params.lh_epsilon = opts.nni_epsilon;
  for (size_t i = 0; i < bsnum; ++i)
  {
    const auto& wgt = instance.bs_reps[i].uint_site_weights;
    assert(!wgt.empty());
    for (const auto& pa: part_assign)
    {
      assert(pa.part_id <= wgt.size());
      sh_params.bsrep_site_weights[i * partnum + pa.part_id] = wgt[pa.part_id].data() + pa.start;
    }
  }

  assert(sh_params.num_bootstraps > 0);

  treeinfo->sh_support(sh_params, instance.sh_support_values);

  if (ParallelContext::master())
  {
    assert(!instance.sh_support_values.empty());
    double avg_sh = 0.;
    size_t num_sh = 0;
    for (double sh: instance.sh_support_values)
    {
      if (!isinf(sh))
      {
        avg_sh += sh;
        num_sh++;
      }
    }
    avg_sh /= num_sh;

    LOG_INFO_TS << "Done! Average SH-aLRT support: " << FMT_PREC2(avg_sh) << endl;
  }

  ParallelContext::global_thread_barrier();
}

void thread_infer_bootstrap(RaxmlInstance& instance, CheckpointManager& cm)
{
  auto const& opts = instance.opts;
  auto const& master_msa = *instance.parted_msa;
  auto& worker = instance.get_worker();
  Checkpoint& checkp = cm.checkpoint();

  bool rapidbs = opts.bs_metrics.count(BranchSupportMetric::rbs);
  unsigned int processed_trees = 0;
  unsigned int rbs_batch_size = 10;

  unique_ptr<TreeInfo> treeinfo;

  auto gather_bs_trees = [&instance, &opts, &cm](unsigned int& batch_start, unsigned int& batch_end) -> void
    {
      ParallelContext::global_thread_barrier();

      if (ParallelContext::group_master_thread())
        cm.gather_bs_trees();

      /* check bootstrapping convergence */
      if (instance.bootstop_checker)
      {
        if (ParallelContext::master())
        {
          Tree tree = instance.random_tree;
          for (unsigned int  i = batch_start; i < batch_end; ++i)
          {
            tree.topology(cm.checkp_file().bs_trees.at(i+1).second);

            instance.bootstop_checker->add_bootstrap_tree(tree);
          }

          instance.bs_converged = instance.bootstop_checker->converged(opts.random_seed);

          if (instance.bs_converged)
          {
            auto num_bs_trees = cm.checkp_file().bs_trees.size();
            LOG_INFO_TS << "Bootstrapping converged after " << num_bs_trees << " replicates." << endl;
          }
        }

        if (ParallelContext::master_thread())
          ParallelContext::mpi_broadcast(&instance.bs_converged, sizeof(bool));
      }

      ParallelContext::global_thread_barrier();

      batch_start = batch_end;
      batch_end = std::min(opts.num_bootstraps, batch_end+opts.bootstop_interval);
    };

  /* infer bootstrap trees if needed */
  auto bs_batch_start = (unsigned int) (instance.bootstop_checker ?
                                        instance.bootstop_checker->num_bs_trees() : cm.checkp_file().bs_trees.size());

  ParallelContext::global_master_broadcast(&bs_batch_start, sizeof(unsigned int));

  if (bs_batch_start == 0)
  {
    if (opts.command == Command::all)
    {
      LOG_INFO << endl;
      LOG_INFO_TS << "ML tree search completed, best tree logLH: " <<
          FMT_LH(cm.checkp_file().ml_trees.best_score()) << endl << endl;
    }

    LOG_INFO_TS << "Starting bootstrapping analysis with " << opts.num_bootstraps
             << " replicates." << endl << endl;
  }
  else
  {
    LOG_INFO_TS << "Continuing bootstrapping analysis with " << opts.num_bootstraps
             << " replicates." << endl << endl;
  }

  auto bs_batch_offset = bs_batch_start % opts.bootstop_interval;
  unsigned int  bs_batch_end = std::min(bs_batch_start - bs_batch_offset + opts.bootstop_interval,
                                        opts.num_bootstraps);
  auto bs_num = worker.bs_trees.cbegin();

  auto ckp_tree_index = instance.run_phase == RaxmlRunPhase::bootstrap ? checkp.tree_index : 0;

  Optimizer optimizer(opts, rapidbs);

  ParallelContext::global_thread_barrier();

  BootstrapGenerator bg;
  auto start_tree_type = instance.opts.use_bs_pars ? StartingTree::parsimony : StartingTree::random;
  while (!instance.bs_converged && bs_num != worker.bs_trees.cend())
  {
    if (ParallelContext::group_master_thread())
    {
      if (instance.opts.use_par_pars)
      {
        auto bs_seed = instance.bs_seeds.at(*bs_num - 1);
        worker.cur_bs_start_tree = generate_tree(instance, start_tree_type, bs_seed);
        worker.cur_bs_rep = bg.generate(*instance.parted_msa, bs_seed, instance.opts.bayesian_bootstrap);
      }
      else
      {
        worker.cur_bs_start_tree = instance.bs_start_trees.at(*bs_num - 1);
        worker.cur_bs_rep = instance.bs_reps.at(*bs_num - 1);
      }
    }
    ParallelContext::thread_barrier();

    // rebalance sites
    if (ParallelContext::group_master_thread() && !opts.bayesian_bootstrap)
    {
      worker.proc_part_assign = balance_load(instance, worker.cur_bs_rep);
    }
    ParallelContext::thread_barrier();

    auto const& proc_part_assign = !worker.proc_part_assign.empty() ? worker.proc_part_assign :
                                                                      instance.proc_part_assign;
    auto const& bs_part_assign = proc_part_assign.at(ParallelContext::local_proc_id());

    if (ckp_tree_index == *bs_num)
    {
      // restore search state from checkpoint (tree + model params)
      treeinfo.reset(new TreeInfo(opts, checkp.tree, master_msa, instance.tip_msa_idmap,
                                  bs_part_assign, worker.cur_bs_rep));
      assign_models(*treeinfo, checkp);
    }
    else
    {
      if (ParallelContext::group_master_thread())
        checkp.tree_index = *bs_num;
      if (rapidbs && (processed_trees % rbs_batch_size != 0))
      {
        /* rapid bootstrap: reuse topology+model params from previous replicate */
        treeinfo.reset(new TreeInfo(opts, checkp.tree, master_msa, instance.tip_msa_idmap,
                                    bs_part_assign, worker.cur_bs_rep));
        assign_models(*treeinfo, checkp);
      }
      else
      {
        treeinfo.reset(new TreeInfo(opts, worker.cur_bs_start_tree, master_msa, instance.tip_msa_idmap,
                                    bs_part_assign, worker.cur_bs_rep));
      }
    }

    treeinfo->set_topology_constraint(instance.constraint_tree);

    /* stopping rule not supported for bootstrapping (yet?) -> disable it */
    optimizer.disable_stopping_rule();

    if (rapidbs)
      optimizer.optimize_topology_rbs(*treeinfo, cm);
    else
      optimizer.optimize_topology(*treeinfo, cm);

    LOG_PROGR << endl;
    LOG_WORKER_TS(LogLevel::info) << "Bootstrap tree #" << *bs_num <<
                                     ", logLikelihood: " << FMT_LH(checkp.loglh()) << endl;
    LOG_PROGR << endl;

    cm.save_bs_tree();
    cm.reset_search_state();

    bs_num++;
    processed_trees++;

    if (bs_num == worker.bs_trees.cend() || *bs_num > bs_batch_end)
      gather_bs_trees(bs_batch_start, bs_batch_end);

    ParallelContext::thread_barrier();
  }

  /* special case: if this worker had no bsreps in last batch, it still must synchronize! */
  if (!instance.bs_converged && bs_batch_start < bs_batch_end)
    gather_bs_trees(bs_batch_start, bs_batch_end);
}

void thread_infer_model(RaxmlInstance& instance, CheckpointManager& cm)
{
  ParallelContext::global_barrier();
  const auto &optimal_models = instance.model_test->optimize_model();

  if (ParallelContext::master_thread())
  {
    /* apply best-fit model(s) to the partitioned MSA */
    for (unsigned p = 0; p < optimal_models.size(); ++p)
    {
      if (instance.opts.command == Command::modeltest)
      {
        // In standalone model test, assign optimized model such that
        // .raxml.bestModel file contains the optimized parameters
        instance.parted_msa->model(p, optimal_models.at(p));
      }
      else
      {
        // If modeltest is run as part of another command (e.g. tree
        // search), only set model type but not the exact parameters to
        // reduce bias when tree search uses a different starting tree
        instance.parted_msa->model(p, Model(optimal_models.at(p).to_string(false)));
      }
    }

    /* IMPORTANT: update empirical params from MSA, eg freqs for +FC models */
    instance.parted_msa->set_model_empirical_params();

    cm.update_models(instance.parted_msa->models());
  }
  ParallelContext::global_barrier();
}

void thread_main(RaxmlInstance& instance, CheckpointManager& cm)
{
  /* wait until master thread prepares all global data */
//  printf("WORKER: %u, LOCAL_THREAD: %u\n", ParallelContext::group_id(), ParallelContext::local_proc_id());
  ParallelContext::global_barrier();

  auto const& opts = instance.opts;
  check_oversubscribe(instance);

  if ((opts.command == Command::search || opts.command == Command::all ||
      opts.command == Command::evaluate || opts.command == Command::sitelh ||
      opts.command == Command::ancestral || opts.command == Command::mutmap ||
      opts.command == Command::autest) && !instance.start_trees.empty())
  {
    thread_infer_ml(instance, cm);
    ParallelContext::global_barrier();
  }

  ParallelContext::global_barrier();

  if ((opts.command == Command::bootstrap || opts.command == Command::all))
  {
    if (opts.bs_metrics.count(BranchSupportMetric::fbp) || opts.bs_metrics.count(BranchSupportMetric::rbs) ||
        opts.bs_metrics.count(BranchSupportMetric::tbe) || opts.bs_metrics.count(BranchSupportMetric::tcf) ||
        opts.bs_metrics.count(BranchSupportMetric::ic1) || opts.bs_metrics.count(BranchSupportMetric::ica))
    {
      thread_infer_bootstrap(instance, cm);
      ParallelContext::global_barrier();
    }

    if (opts.bs_metrics.count(BranchSupportMetric::sh_alrt))
    {
      thread_infer_sh(instance, cm);
      ParallelContext::global_barrier();
    }
  }

  (instance.start_trees.size() > 1 ? LOG_RESULT : LOG_INFO) << endl;
}

void master_main(RaxmlInstance& instance, CheckpointManager& cm)
{
  auto const& opts = instance.opts;

  /* init load balancer */
  switch(opts.load_balance_method)
  {
    case LoadBalancing::naive:
      break;
    case LoadBalancing::kassian:
      instance.load_balancer.reset(new KassianLoadBalancer());
      break;
    case LoadBalancing::benoit:
      instance.load_balancer.reset(new BenoitLoadBalancer());
      break;
    default:
      assert(0);
  }

  // use naive coarse-grained load balancer for now
  instance.coarse_load_balancer.reset(new SimpleCoarseLoadBalancer());

  /* if resuming from a checkpoint, use binary MSA (if exists) */
  if (!opts.redo_mode &&
      sysutil_file_exists(opts.checkp_file()) &&
      sysutil_file_exists(opts.binary_msa_file()) &&
      RBAStream::rba_file(opts.binary_msa_file(), true))
  {
    instance.opts.msa_file = opts.binary_msa_file();
    if (!instance.opts.auto_model())
      instance.opts.model_file = "";
    instance.opts.msa_format = FileFormat::binary;
    instance.resumed_from_checkpoint = true;
  }

  // load MSA
  load_parted_msa(instance);
  assert(instance.parted_msa);
  auto& parted_msa = *instance.parted_msa;

  autotune_start_trees(instance);

  load_constraint(instance);

  check_options(instance);

  /* init template tree */
  srand(instance.opts.random_seed);
  instance.random_tree = generate_tree(instance, StartingTree::random, (unsigned int) rand());

  // read start trees from file to avoid re-generation
  // NOTE: doesn't work for OLD constrained tree search
  if (!instance.opts.redo_mode && sysutil_file_exists(instance.opts.start_tree_file()) &&
      instance.opts.num_searches > 0 &&
      !(instance.opts.constraint_tree_file.empty() && instance.opts.use_old_constraint))
  {
    LOG_INFO << endl << "NOTE: Loading existing starting trees from file: "
             << instance.opts.start_tree_file() << endl << endl;
    load_start_trees(instance);
  }

  /* load/create starting tree if not already loaded from checkpoint */
  if (instance.start_trees.size() < opts.num_searches)
  {
    if (ParallelContext::master_rank() || opts.start_tree_file().empty() ||
        (!opts.constraint_tree_file.empty() && opts.use_old_constraint))
    {
      /* only master MPI rank generates starting trees (doesn't work with old constrained search) */
      build_start_trees(instance);
      ParallelContext::global_mpi_barrier();
    }
    else
    {
      /* non-master ranks load starting trees from a file */
      ParallelContext::global_mpi_barrier();
      load_start_trees(instance, true);
    }
  }

  autotune_threads(instance);

  check_options_perf(instance);

  // TEMP WORKAROUND: here we reset random seed once again to make sure that BS replicates
  // are not affected by the number of ML search starting trees that has been generated before
  srand(instance.opts.random_seed);

  /* generate bootstrap replicates */
  generate_bootstraps(instance, cm.checkp_file());

  /* load checkpoint */
  load_checkpoint(instance, cm);

  /* clear old results files */
  if (ParallelContext::master_rank())
    instance.opts.remove_result_files();

  /* initialize and perform modeltesting */
  autoselect_models(instance, cm);

  /* in stand-along model selection mode, we are already done */
  if (opts.command == Command::modeltest)
    return;

  auto threads_per_worker = opts.num_threads * opts.num_ranks / opts.num_workers;
  LOG_INFO << "Parallelization scheme: " << opts.num_workers << " worker(s) x "
           << threads_per_worker << " thread(s)" << endl << endl;

  ParallelContext::init_pthreads(opts, std::bind(thread_main,
                                                std::ref(instance),
                                                std::ref(cm)));

  /* init workers */
  assert(opts.num_workers > 0);
  for (size_t i = 0; i < ParallelContext::num_local_groups(); ++i)
  {
    const auto& grp = ParallelContext::thread_group(i);
    instance.workers.emplace_back(instance, grp.group_id);
  }

  instance.bs_converged = false;

  init_parallel_buffers(instance);

  /* load checkpoint */
  disseminate_checkpoint(instance, cm);

  LOG_VERB << endl << "Initial model parameters:" << endl;
  for (size_t p = 0; p < parted_msa.part_count(); ++p)
  {
    LOG_VERB << "   Partition: " << parted_msa.part_info(p).name() << endl <<
        parted_msa.model(p) << endl;
  }

  /* run load balancing algorithm */
  balance_load(instance);

  /* lazy-load part of the alignment assigned to the current MPI rank */
  if (opts.msa_format == FileFormat::binary && opts.use_rba_partload)
  {
    // doesn't work with coarse-grained parallelization!
    assert(ParallelContext::num_groups() == 1);

    // collect PartitionAssignments from all worker threads
    PartitionAssignment local_part_ranges;
    for (size_t i = 0; i < opts.num_threads; ++i)
    {
      auto thread_ranges = instance.proc_part_assign.at(ParallelContext::local_proc_id() + i);
      for (auto& r: thread_ranges)
      {
        local_part_ranges.assign_sites(r.part_id, r.start, r.length);
      }
    }

    LOG_DEBUG << "Loading MSA segments from RBA file..." << endl;
    RBAStream bs(opts.msa_file);
    bs >> RBAStream::RBAOutput(parted_msa, RBAStream::RBAElement::seqdata, &local_part_ranges);
  }

  balance_load_coarse(instance, cm.checkp_file());

  init_ancestral(instance);

  init_persite_loglh(instance);

  init_stop_criterion(instance);

  // Main routines
  thread_main(instance, cm);

  if (ParallelContext::master_rank())
  {
    instance.ml_tree = cm.checkp_file().best_tree();

    if (opts.command == Command::all ||
        (opts.command == Command::bootstrap && !instance.start_trees.empty()))
    {
      auto& checkp = cm.checkp_file();

      TreeTopologyList bs_trees;
      for (auto& t: checkp.bs_trees)
        bs_trees.push_back(t.second.second);

      /* in bootstrapping mode, we use starting tree provided via --tree as a reference tree */
      if (opts.command == Command::bootstrap)
      {
        assert(!instance.start_trees.empty());
        instance.ml_tree.tree = instance.start_trees.at(0);
      }

      draw_bootstrap_support(instance, instance.ml_tree.tree, bs_trees);
    }

    if (!instance.ml_tree.models.empty())
    {
      const auto& ml_models = instance.ml_tree.models;
      assert(ml_models.size() == parted_msa.part_count());
      for (size_t p = 0; p < parted_msa.part_count(); ++p)
        parted_msa.model(p, ml_models.at(p));
    }
  }

}

int clean_exit(int retval)
{
  ParallelContext::finalize(retval != EXIT_SUCCESS);
  return retval;
}

int internal_main(int argc, char** argv, void* comm)
{
  int retval = EXIT_SUCCESS;

  {
    RaxmlInstance instance;
    auto& opts = instance.opts;

    ParallelContext::init_mpi(argc, argv, comm);

    opts.num_ranks = (unsigned int) ParallelContext::num_ranks();

    logger().add_log_stream(&cout);

    CommandLineParser cmdline;
    try
    {
      cmdline.parse_options(argc, argv, opts);
    }
    catch (OptionException &e)
    {
      LOG_INFO << "ERROR: " << e.message() << std::endl;
      return clean_exit(EXIT_FAILURE);
    }

    /* handle trivial commands first */
    switch (opts.command)
    {
      case Command::help:
        print_banner();
        cmdline.print_help();
        return clean_exit(EXIT_SUCCESS);
        break;
      case Command::version:
        print_banner();
        return clean_exit(EXIT_SUCCESS);
        break;
      case Command::evaluate:
      case Command::search:
      case Command::bootstrap:
      case Command::all:
      case Command::support:
      case Command::start:
      case Command::terrace:
      case Command::bsmsa:
      case Command::rfdist:
      case Command::consense:
      case Command::sitelh:
      case Command::ancestral:
      case Command::mutmap:
      case Command::modeltest:
        if (!opts.redo_mode && opts.result_files_exist())
        {
          LOG_ERROR << endl << "ERROR: Result files for the run with prefix `" <<
                              (opts.outfile_prefix.empty() ? opts.msa_file : opts.outfile_prefix) <<
                              "` already exist!\n" <<
                              "Please either choose a new prefix, remove old files, or add "
                              "--redo command line switch to overwrite them." << endl << endl;
          return clean_exit(EXIT_FAILURE);
        }
        break;
      case Command::bsconverge:
      default:
        break;
    }

    /* now get to the real stuff */
    try
    {
      // make sure all MPI ranks use the same random seed
      ParallelContext::mpi_broadcast(&opts.random_seed, sizeof(unsigned int));
      srand(opts.random_seed);

      logger().log_level(instance.opts.log_level);
      logger().precision(instance.opts.precision);

      /* only master process writes the log file */
      if (ParallelContext::master() && !instance.opts.log_file().empty())
      {
        auto mode = !instance.opts.redo_mode && sysutil_file_exists(instance.opts.checkp_file()) ?
            ios::app : ios::out;
        logger().set_log_filename(opts.log_file(), mode);
      }

      print_banner();
      LOG_INFO << opts;

      check_options_early(opts);

      if (!opts.use_energy_monitor)
        global_energy_monitor.disable();

      if (opts.redo_mode)
      {
        LOG_WARN << "WARNING: Running in REDO mode: existing checkpoints are ignored, "
            "and all result files will be overwritten!" << endl << endl;

        if (ParallelContext::master())
          opts.remove_tmp_files();
      }

      if (opts.force_mode)
      {
        LOG_WARN << "WARNING: Running in FORCE mode: "
                 << (opts.safety_checks.isnone() ? "all" : "some")
                 << " safety checks are disabled!"
                 << endl << endl;
      }

      /* init bootstopping */
      switch (opts.bootstop_criterion)
      {
        case BootstopCriterion::autoMRE:
          instance.bootstop_checker.reset(new BootstopCheckMRE(opts.num_bootstraps,
                                                               opts.bootstop_cutoff,
                                                               opts.bootstop_permutations));
          break;
        case BootstopCriterion::none:
          break;
        default:
          throw runtime_error("Only autoMRE bootstopping criterion is supported for now, sorry!");
      }

      CheckpointManager cm(opts);

      /* by default, use all available threads for parsimony tree inference */
      instance.num_threads_parsimony = opts.num_threads ? opts.num_threads : opts.num_threads_max;

      // Difficulty Predictor for adaptive RAxML-NG
      // The Difficulty Predictor is one object shared by all threads (in any parallelization scheme)
      if (opts.use_pythia)
        instance.msa_diff_predictor = make_shared<DifficultyPredictor>();

      switch (opts.command)
      {
        case Command::sitelh:
          /* checkpointing not supported */
          cm.disable();
          /* fall through */
        case Command::evaluate:
        case Command::search:
        case Command::bootstrap:
        case Command::all:
        case Command::ancestral:
        case Command::mutmap:
        case Command::modeltest:
        {
          master_main(instance, cm);
          break;
        }
        case Command::support:
          command_support(instance);
          break;
        case Command::bsconverge:
          command_bootstop(instance);
          break;
  #ifdef _RAXML_TERRAPHAST
        case Command::terrace:
        {
          load_parted_msa(instance);
          assert(!opts.tree_file.empty());
          LOG_INFO << "Loading tree from: " << opts.tree_file << endl << endl;
          if (!sysutil_file_exists(opts.tree_file))
            throw runtime_error("File not found: " + opts.tree_file);
          instance.start_tree_stream.reset(new NewickStream(opts.tree_file, std::ios::in));
          Tree tree = generate_tree(instance, StartingTree::user, 0);
          check_terrace(instance, tree);
          break;
        }
  #endif
        case Command::check:
          opts.use_pattern_compression = false;
          opts.use_pythia = false;
          /* fall through */
        case Command::parse:
        {
          if (ParallelContext::master_rank())
          {
            load_parted_msa(instance);
            load_constraint(instance);
            build_start_trees(instance);

            LOG_INFO << endl;

            if (opts.command == Command::parse)
              print_resources(instance);

            LOG_INFO  << "Alignment can be successfully read by RAxML-NG." << endl << endl;

            if (!opts.tree_file.empty() && !instance.constraint_tree.empty())
            {
              LOG_INFO << "All starting trees (" << opts.num_searches
                       << ") are compatible with the topological constraint." << endl << endl;
            }
          }

          if (ParallelContext::num_nodes() > 1)
            LOG_WARN  << "WARNING: Running --parse on multiple nodes is wasting resources!" << endl << endl;

        break;
      }
      case Command::pythia:
      {
        load_parted_msa(instance);
        break;
      }
      case Command::start:
      {
        load_parted_msa(instance);
        load_constraint(instance);
        autotune_start_trees(instance);
        build_start_trees(instance);
        if (!opts.start_tree_file().empty())
        {
          LOG_INFO << "\nAll starting trees saved to: " <<
              sysutil_realpath(opts.start_tree_file()) << endl << endl;
        }
        else
        {
          LOG_INFO << "\nStarting trees have been successfully generated." << endl << endl;
        }
        break;
      }
      case Command::bsmsa:
      {
        command_bsmsa(instance, cm.checkp_file());
        break;
      }
      case Command::rfdist:
      {
        command_rfdist(instance);
        break;
      }
      case Command::consense:
      {
        command_consense(instance);
        break;
      }
      case Command::autest:
      {
        cm.disable();

        master_main(instance, cm);
        ParallelContext::finalize_threads();

        instance.au_test = std::make_shared<AuTest>(instance.parted_msa, instance.persite_loglh,
                                                    opts.num_au_reps, opts.random_seed);
        instance.au_test->significance_cutoff(opts.au_cutoff);

        command_au_test(instance);
        break;
      }
      case Command::none:
      default:
        LOG_ERROR << "Unknown command!" << endl;
        retval = EXIT_FAILURE;
    }

      /* finalize */
      finalize_energy(instance, cm.checkp_file());
      if (ParallelContext::master_rank())
      {
        print_final_output(instance, cm.checkp_file());
      }

      /* analysis finished successfully, remove checkpoint and temp files */
      if (ParallelContext::group_master_rank())
      {
        cm.remove();
        opts.remove_tmp_files();
      }
    }
    catch(exception& e)
    {
      LOG_ERROR << endl << "ERROR: " << e.what() << endl << endl;
      retval = EXIT_FAILURE;
    }
  }

  return clean_exit(retval);
}


#ifdef _RAXML_BUILD_AS_LIB

extern "C" int dll_main(int argc, char** argv, void* comm)
{
  return internal_main(argc, argv, comm);
}

#else

int main(int argc, char** argv)
{
  auto retval = internal_main(argc, argv, 0);
  return retval;
}

#endif
