#include <algorithm>

#include "TreeInfo.hpp"
#include "ParallelContext.hpp"
#include "corax/tree/treeinfo.h"

const intVector PARAM_OPT_ORDER_DEFAULT = {CORAX_OPT_PARAM_SUBST_RATES, CORAX_OPT_PARAM_FREQUENCIES,
                                           CORAX_OPT_PARAM_ALPHA, CORAX_OPT_PARAM_PINV,
                                           CORAX_OPT_PARAM_FREE_RATES, CORAX_OPT_PARAM_BRANCHES_ITERATIVE};

const  intVector PARAM_OPT_ORDER_MODELTEST = {CORAX_OPT_PARAM_BRANCHES_ITERATIVE, CORAX_OPT_PARAM_PINV,
                                              CORAX_OPT_PARAM_FREQUENCIES, CORAX_OPT_PARAM_ALPHA,
                                              CORAX_OPT_PARAM_SUBST_RATES, CORAX_OPT_PARAM_FREE_RATES };

using namespace std;

TreeInfo::TreeInfo(const Options &opts, const Tree &tree, const PartitionedMSA &parted_msa,
                   const IDVector &tip_msa_idmap,
                   const PartitionAssignment &part_assign,
                   const Model *override_model) {
  init(opts, tree, parted_msa, tip_msa_idmap, part_assign, BootstrapReplicate(), override_model);
}

TreeInfo::TreeInfo(const Options &opts, const Tree &tree, const PartitionedMSA &parted_msa,
                   const IDVector &tip_msa_idmap,
                   const PartitionAssignment &part_assign,
                   const BootstrapReplicate &site_weights) {
  init(opts, tree, parted_msa, tip_msa_idmap, part_assign, site_weights, nullptr);
}

TreeInfo::TreeInfo(const Options &opts, const Tree &tree, const PartitionedMSA &parted_msa,
                   const IDVector &tip_msa_idmap, const PartitionAssignment &part_assign,
                   size_t partition_id, const Model &model) {
  init(opts, tree, parted_msa, tip_msa_idmap, part_assign, BootstrapReplicate(), partition_id, model);
}

TreeInfo::TreeInfo(TreeInfo &&other) noexcept : _pll_treeinfo(std::move(other._pll_treeinfo)),
                                                _parts_master(std::move(other._parts_master)),
                                                _brlen_opt_method(std::move(other._brlen_opt_method)),
                                                _brlen_min(std::move(other._brlen_min)),
                                                _brlen_max(std::move(other._brlen_max)),
                                                _check_lh_impr(std::move(other._check_lh_impr)),
                                                _use_old_constraint(std::move(other._use_old_constraint)),
                                                _use_spr_fastclv(std::move(other._use_spr_fastclv)),
                                                _lh_epsilon(std::move(other._lh_epsilon)),
                                                _param_epsilon(std::move(other._param_epsilon)),
                                                _partition_contributions(std::move(other._partition_contributions)),
                                                _freerate_opt(std::move(other._freerate_opt)),
                                                _param_opt_order(std::move(other._param_opt_order))
{
  // take ownership of the corax allocation
  other._pll_treeinfo = nullptr;
}

// modeltest edition
// TODO try to merge with regular init()
void TreeInfo::init(const Options &opts, const Tree &tree, const PartitionedMSA &parted_msa,
                    const IDVector &tip_msa_idmap,
                    const PartitionAssignment &part_assign,
                    const BootstrapReplicate &site_weights,
                    size_t single_partition_id, const Model &model)
{
  _brlen_min = opts.brlen_min;
  _brlen_max = opts.brlen_max;
  _brlen_opt_method = opts.brlen_opt_method;
  _check_lh_impr = opts.safety_checks.isset(SafetyCheck::model_lh_impr);
  _use_old_constraint = opts.use_old_constraint;
  _use_spr_fastclv = opts.use_spr_fastclv;
  _lh_epsilon = opts.lh_epsilon;
  _param_epsilon = RAXML_PARAM_EPSILON;
  _param_opt_order = PARAM_OPT_ORDER_MODELTEST;

  /* during model testing, use EM+Brent by default since it is faster */
  _freerate_opt = (opts.free_rate_opt_method != FreerateOptMethod::AUTO) ?
                                          opts.free_rate_opt_method : FreerateOptMethod::EM_BRENT;

  size_t partition_count = 1;

  _partition_contributions.resize(partition_count);
  double total_weight = 0;

  _pll_treeinfo = corax_treeinfo_create(corax_utree_graph_clone(&tree.pll_utree_root()),
                                        (unsigned int) tree.num_tips(),
                                        (unsigned int) partition_count,
                                        opts.brlen_linkage);

  coraxlib_check_error("ERROR creating treeinfo structure");
  assert(_pll_treeinfo);

  // init partitions
  int optimize_branches = opts.optimize_brlen ? CORAX_OPT_PARAM_BRANCHES_ITERATIVE : 0;

  const PartitionInfo &pinfo = parted_msa.part_info(single_partition_id);

  const auto &weights = site_weights.uint_site_weights.empty() ? pinfo.msa().weights() :
      site_weights.uint_site_weights.at(single_partition_id);
  const auto &fp_weights = site_weights.fp_site_weights.empty() ? doubleVector() :
      site_weights.fp_site_weights.at(single_partition_id);


  int params_to_optimize = opts.optimize_model ? model.params_to_optimize() : 0;
  params_to_optimize |= optimize_branches;

  if (fp_weights.empty())
    _partition_contributions[0] = std::accumulate(weights.begin(), weights.end(), 0);
  else
  {
    _partition_contributions[0] = 0;
    assert (!fp_weights.empty());
    for (size_t i = 0; i < fp_weights.size(); ++i)
    {
      _partition_contributions[0] += (weights.empty() ? 1 : weights[i]) * fp_weights[i];
    }

  }
  total_weight += _partition_contributions[0];

  /* create and init PLL partition structure */
  const auto part_range = part_assign[0];
  corax_partition_t *partition = create_pll_partition(opts, pinfo.msa(), model, tip_msa_idmap,
                                                      part_range, weights, fp_weights);

  int retval = corax_treeinfo_init_partition(_pll_treeinfo, 0, partition,
                                             params_to_optimize,
                                             model.gamma_mode(),
                                             model.alpha(),
                                             model.ratecat_submodels().data(),
                                             model.submodel(0).rate_sym().data());

  if (!retval) {
    assert(corax_errno);
    coraxlib_check_error("ERROR adding treeinfo partition");
  }

  // set per-partition branch lengths or scalers
  if (opts.brlen_linkage == CORAX_BRLEN_SCALED) {
    assert(_pll_treeinfo->brlen_scalers);
    _pll_treeinfo->brlen_scalers[0] = model.brlen_scaler();
  } else if (opts.brlen_linkage == CORAX_BRLEN_UNLINKED && !tree.partition_brlens().empty()) {
    assert(_pll_treeinfo->branch_lengths[0]);
    memcpy(_pll_treeinfo->branch_lengths[0], tree.partition_brlens(single_partition_id).data(),
           tree.num_branches() * sizeof(double));
  }

  if (part_range.master()) {
    _parts_master.insert(0);
  } else {
      _pll_treeinfo->params_to_optimize[0] = params_to_optimize;
  }

  // finalize partition contribution computation
  for (auto &c: _partition_contributions)
    c /= total_weight;
}

void TreeInfo::init(const Options &opts, const Tree &tree, const PartitionedMSA &parted_msa,
                    const IDVector &tip_msa_idmap,
                    const PartitionAssignment &part_assign,
                    const BootstrapReplicate &site_weights,
                    const Model *override_model)
{
  _brlen_min = opts.brlen_min;
  _brlen_max = opts.brlen_max;
  _brlen_opt_method = opts.brlen_opt_method;
  _check_lh_impr = opts.safety_checks.isset(SafetyCheck::model_lh_impr);
  _use_old_constraint = opts.use_old_constraint;
  _use_spr_fastclv = opts.use_spr_fastclv;
  _lh_epsilon = opts.lh_epsilon;
  _param_epsilon = RAXML_PARAM_EPSILON;
  _param_opt_order = PARAM_OPT_ORDER_DEFAULT;

  /* during tree search  use LBFGSB by default since it is more accurate */
  _freerate_opt = (opts.free_rate_opt_method != FreerateOptMethod::AUTO) ?
                                          opts.free_rate_opt_method : FreerateOptMethod::LBFGSB;


  _partition_contributions.resize(parted_msa.part_count());
  double total_weight = 0;

  _pll_treeinfo = corax_treeinfo_create(corax_utree_graph_clone(&tree.pll_utree_root()),
                                        (unsigned int) tree.num_tips(),
                                        (unsigned int) parted_msa.part_count(),
                                        opts.brlen_linkage);

  coraxlib_check_error("ERROR creating treeinfo structure");
  assert(_pll_treeinfo);

  corax_treeinfo_set_parallel_context(_pll_treeinfo, (void *) nullptr,
                                      ParallelContext::parallel_reduce_cb);

  // init partitions
  int optimize_branches = opts.optimize_brlen ? CORAX_OPT_PARAM_BRANCHES_ITERATIVE : 0;

  for (size_t p = 0; p < parted_msa.part_count(); ++p)
  {
    const PartitionInfo &pinfo = parted_msa.part_info(p);
    const Model &model = override_model == nullptr ? pinfo.model() : *override_model;
    const auto &weights = site_weights.uint_site_weights.empty() ? pinfo.msa().weights() :
        site_weights.uint_site_weights.at(p);
    const auto &fp_weights = site_weights.fp_site_weights.empty() ? doubleVector() :
        site_weights.fp_site_weights.at(p);
    int params_to_optimize = opts.optimize_model ? model.params_to_optimize() : 0;
    params_to_optimize |= optimize_branches;

    if (fp_weights.empty())
      _partition_contributions[p] = std::accumulate(weights.begin(), weights.end(), 0);
    else
    {
      // TODO check what is the correct way to compute this
      //      _partition_contributions[p] = std::accumulate(weights.begin(), weights.end(), 0);
      _partition_contributions[p] = 0;
      assert (!fp_weights.empty());
      for (size_t i = 0; i < fp_weights.size(); ++i)
      {
        _partition_contributions[p] += (weights.empty() ? 1 : weights[i]) * fp_weights[i];
      }
    }
    total_weight += _partition_contributions[p];

    PartitionAssignment::const_iterator part_range = part_assign.find(p);
    if (part_range != part_assign.end())
    {
      /* create and init PLL partition structure */
      corax_partition_t *partition = create_pll_partition(opts, pinfo.msa(), model,
                                                          tip_msa_idmap, *part_range, weights, fp_weights);

      int retval = corax_treeinfo_init_partition(_pll_treeinfo,
                                                 (unsigned int) p,
                                                 partition,
                                                 params_to_optimize,
                                                 model.gamma_mode(),
                                                 model.alpha(),
                                                 model.ratecat_submodels().data(),
                                                 model.submodel(0).rate_sym().data());

      if (!retval)
      {
        assert(corax_errno);
        coraxlib_check_error("ERROR adding treeinfo partition");
      }

      // set per-partition branch lengths or scalers
      if (opts.brlen_linkage == CORAX_BRLEN_SCALED)
      {
        assert(_pll_treeinfo->brlen_scalers);
        _pll_treeinfo->brlen_scalers[p] = model.brlen_scaler();
      }
      else if (opts.brlen_linkage == CORAX_BRLEN_UNLINKED && !tree.partition_brlens().empty())
      {
        assert(_pll_treeinfo->branch_lengths[p]);
        memcpy(_pll_treeinfo->branch_lengths[p], tree.partition_brlens(p).data(),
               tree.num_branches() * sizeof(double));
      }

      if (part_range->master())
        _parts_master.insert(p);
    }
    else
    {
      // this partition will be processed by other threads, but we still need to know
      // which parameters to optimize
      _pll_treeinfo->params_to_optimize[p] = params_to_optimize;
    }
  }

  corax_treeinfo_set_partition_linkage(_pll_treeinfo,
                                       parted_msa.subst_linkage().data(),
                                       parted_msa.freqs_linkage().data());

  // finalize partition contribution computation
  for (auto &c: _partition_contributions)
    c /= total_weight;
}

TreeInfo::~TreeInfo()
{
  if (_pll_treeinfo) {
    for (unsigned int i = 0; i < _pll_treeinfo->partition_count; ++i) {
      if (_pll_treeinfo->partitions[i])
        corax_partition_destroy(_pll_treeinfo->partitions[i]);
    }

    corax_utree_graph_destroy(_pll_treeinfo->root, NULL);
    corax_treeinfo_destroy(_pll_treeinfo);
  }
}

void TreeInfo::assert_lh_improvement(double old_lh, double new_lh, const std::string &where)
{
  if (_check_lh_impr && !(old_lh - new_lh < -new_lh * RAXML_LOGLH_TOLERANCE)) {
    throw runtime_error((where.empty() ? "" : "[" + where + "] ") +
                        "Worse log-likelihood after optimization!\n" +
                        "Old: " + to_string(old_lh) + "\n"
                        "New: " + to_string(new_lh) + "\n" +
                        "NOTE: You can disable this check with '--force model_lh_impr'");
  }
}


Tree TreeInfo::tree() const
{
  if (!_pll_treeinfo)
    return Tree();

  Tree tree(*_pll_treeinfo->tree);

  if (_pll_treeinfo->brlen_linkage == CORAX_BRLEN_UNLINKED) {
    // set per-partition branch lengths
    for (unsigned int i = 0; i < _pll_treeinfo->partition_count; ++i) {
      assert(_pll_treeinfo->branch_lengths[i]);
      doubleVector brlens(_pll_treeinfo->branch_lengths[i],
                          _pll_treeinfo->branch_lengths[i] + tree.num_branches());
      tree.add_partition_brlens(std::move(brlens));
    }

    // compute a weighted average of per-partition brlens
    tree.apply_avg_brlens(_partition_contributions);
  }

  return tree;
}

Tree TreeInfo::tree(size_t partition_id) const
{
  if (!_pll_treeinfo)
    return Tree();

  if (partition_id >= _pll_treeinfo->partition_count)
    throw out_of_range("Partition ID out of range");

  PllUTreeUniquePtr pll_utree(corax_treeinfo_get_partition_tree(_pll_treeinfo, partition_id));

  if (!pll_utree) {
    assert(corax_errno);
    coraxlib_check_error("treeinfo: cannot get partition tree");
  }

  return Tree(pll_utree);
}

void TreeInfo::tree(const Tree &tree)
{
  _pll_treeinfo->root = corax_utree_graph_clone(&tree.pll_utree_root());
}

double TreeInfo::loglh(bool incremental)
{
  return corax_treeinfo_compute_loglh(_pll_treeinfo, incremental ? 1 : 0);
}

double TreeInfo::persite_loglh(std::vector<double *> part_site_lh, bool incremental)
{
  assert(part_site_lh.size() == _pll_treeinfo->partition_count);
  return corax_treeinfo_compute_loglh_persite(_pll_treeinfo, incremental ? 1 : 0, 1,
                                              part_site_lh.data());
}


void TreeInfo::model(size_t partition_id, const Model &model)
{
  if (partition_id >= _pll_treeinfo->partition_count)
    throw out_of_range("Partition ID out of range");

  if (!_pll_treeinfo->partitions[partition_id])
    return;

  assign(_pll_treeinfo->partitions[partition_id], model);
  _pll_treeinfo->alphas[partition_id] = model.alpha();
  if (_pll_treeinfo->brlen_scalers)
    _pll_treeinfo->brlen_scalers[partition_id] = model.brlen_scaler();
}

//#define DBG printf

double TreeInfo::optimize_branches(double lh_epsilon, double brlen_smooth_factor)
{
  /* update all CLVs and p-matrices before calling BLO */
  double new_loglh = loglh();

  if (_pll_treeinfo->params_to_optimize[0] & CORAX_OPT_PARAM_BRANCHES_ITERATIVE)
  {
    Tree old_tree(*_pll_treeinfo->tree);

    int max_iters = (int) floor(brlen_smooth_factor * RAXML_BRLEN_SMOOTHINGS);
    new_loglh = -1 * corax_algo_opt_brlen_treeinfo(_pll_treeinfo,
                                                   _brlen_min,
                                                   _brlen_max,
                                                   lh_epsilon,
                                                   max_iters,
                                                   _brlen_opt_method,
                                                   CORAX_OPT_BRLEN_OPTIMIZE_ALL
                );

    if (corax_errno == CORAX_OPT_ERROR_NEWTON_WORSE_LK &&
        _pll_treeinfo->brlen_linkage != CORAX_BRLEN_UNLINKED)
    {
      LOG_WARN << "WARNING: " << string(corax_errmsg) << endl;

      /* fallback to nr_safe mode (check loglh after every branch opt) */
      _brlen_opt_method = CORAX_OPT_BLO_NEWTON_SAFE;
      corax_reset_error();

      /* retore old branch lengths */
      auto old_brlens = old_tree.brlens();
      auto corax_tree =  _pll_treeinfo->tree;
      for (size_t i = 0; i < corax_tree->tip_count + corax_tree->inner_count; ++i)
      {
        auto node = corax_tree->nodes[i];
        auto length = old_brlens[node->pmatrix_index];
        corax_utree_set_length(node, length);
      }

      new_loglh = loglh();

      new_loglh = -1 * corax_algo_opt_brlen_treeinfo(_pll_treeinfo,
                                                     _brlen_min,
                                                     _brlen_max,
                                                     lh_epsilon,
                                                     max_iters,
                                                     _brlen_opt_method,
                                                     CORAX_OPT_BRLEN_OPTIMIZE_ALL
                  );
    }

    LOG_DEBUG << "\t - after brlen: logLH = " << new_loglh << endl;

    coraxlib_check_error("ERROR in branch length optimization");
    assert(isfinite(new_loglh));
  }

  /* optimize brlen scalers, if needed */
  if (_pll_treeinfo->brlen_linkage == CORAX_BRLEN_SCALED &&
      _pll_treeinfo->partition_count > 1)
  {
    new_loglh = -1 * corax_algo_opt_brlen_scalers_treeinfo(_pll_treeinfo,
                                                           RAXML_BRLEN_SCALER_MIN,
                                                           RAXML_BRLEN_SCALER_MAX,
                                                           _brlen_min,
                                                           _brlen_max,
                                                           _param_epsilon);

    LOG_DEBUG << "\t - after brlen scalers: logLH = " << new_loglh << endl;

    coraxlib_check_error("ERROR in brlen scaler optimization");
    assert(isfinite(new_loglh));
  }

  return new_loglh;
}

double TreeInfo::optimize_params(int params_to_optimize, double lh_epsilon)
{
  assert(!corax_errno);

  double
      cur_loglh = loglh(),
      new_loglh = cur_loglh;

  for (auto param: !_param_opt_order.empty() ? _param_opt_order : PARAM_OPT_ORDER_DEFAULT)
  {
    switch (param)
    {
      case CORAX_OPT_PARAM_SUBST_RATES:
        /* optimize SUBSTITUTION RATES */
        if (params_to_optimize & CORAX_OPT_PARAM_SUBST_RATES)
        {
          new_loglh = -1 * corax_algo_opt_subst_rates_treeinfo(_pll_treeinfo,
                                                               0,
                                                               CORAX_OPT_MIN_SUBST_RATE,
                                                               CORAX_OPT_MAX_SUBST_RATE,
                                                               RAXML_BFGS_FACTOR,
                                                               _param_epsilon);

          LOG_DEBUG << "\t - after rates: logLH = " << new_loglh << endl;

          coraxlib_check_error("ERROR in substitution rates optimization");
          assert_lh_improvement(cur_loglh, new_loglh, "RATES");
          cur_loglh = new_loglh;
        }
        break;
      case CORAX_OPT_PARAM_FREQUENCIES:
        /* optimize BASE FREQS */
        if (params_to_optimize & CORAX_OPT_PARAM_FREQUENCIES)
        {
          new_loglh = -1 * corax_algo_opt_frequencies_treeinfo(_pll_treeinfo,
                                                               0,
                                                               CORAX_OPT_MIN_FREQ,
                                                               CORAX_OPT_MAX_FREQ,
                                                               RAXML_BFGS_FACTOR,
                                                               _param_epsilon);

          LOG_DEBUG << "\t - after freqs: logLH = " << new_loglh << endl;

          coraxlib_check_error("ERROR in base frequencies optimization");
          assert_lh_improvement(cur_loglh, new_loglh, "FREQS");
          cur_loglh = new_loglh;
        }
        break;
      case CORAX_OPT_PARAM_ALPHA:
        // TODO: co-optimization of PINV and ALPHA, mb with multiple starting points
        /* optimize ALPHA */
        if (params_to_optimize & CORAX_OPT_PARAM_ALPHA) 
        {
          new_loglh = -1 * corax_algo_opt_onedim_treeinfo(_pll_treeinfo,
                                                          CORAX_OPT_PARAM_ALPHA,
                                                          CORAX_OPT_MIN_ALPHA,
                                                          CORAX_OPT_MAX_ALPHA,
                                                          _param_epsilon);

          LOG_DEBUG << "\t - after alpha: logLH = " << new_loglh << endl;

          coraxlib_check_error("ERROR in alpha parameter optimization");
          assert_lh_improvement(cur_loglh, new_loglh, "ALPHA");
          cur_loglh = new_loglh;
        }
        break;
      case CORAX_OPT_PARAM_PINV:
        /* optimize PINV */
        if (params_to_optimize & CORAX_OPT_PARAM_PINV)
        {
          new_loglh = -1 * corax_algo_opt_onedim_treeinfo(_pll_treeinfo,
                                                          CORAX_OPT_PARAM_PINV,
                                                          CORAX_OPT_MIN_PINV,
                                                          CORAX_OPT_MAX_PINV,
                                                          _param_epsilon);

          LOG_DEBUG << "\t - after p-inv: logLH = " << new_loglh << endl;

          coraxlib_check_error("ERROR in p-inv optimization");
          assert_lh_improvement(cur_loglh, new_loglh, "PINV");
          cur_loglh = new_loglh;
        }
        break;
      case CORAX_OPT_PARAM_FREE_RATES:
        /* optimize FREE RATES and WEIGHTS */
        if (params_to_optimize & CORAX_OPT_PARAM_FREE_RATES)
        {
          switch (_freerate_opt)
          {
            case FreerateOptMethod::EM_BFGS:
            case FreerateOptMethod::EM_BRENT:
            {
              const corax_bool_t use_brent = _freerate_opt == FreerateOptMethod::EM_BRENT;
              new_loglh = -1 * corax_algo_opt_rates_weights_em_treeinfo(_pll_treeinfo,
                                                                        RAXML_FREERATE_MIN,
                                                                        RAXML_FREERATE_MAX,
                                                                        _brlen_min,
                                                                        _brlen_max,
                                                                        RAXML_BFGS_FACTOR,
                                                                        _param_epsilon,
                                                                        lh_epsilon,
                                                                        use_brent);
              break;
            }
            case FreerateOptMethod::LBFGSB:
            case FreerateOptMethod::AUTO:
              new_loglh = -1 * corax_algo_opt_rates_weights_treeinfo(_pll_treeinfo,
                                                                     RAXML_FREERATE_MIN,
                                                                     RAXML_FREERATE_MAX,
                                                                     _brlen_min,
                                                                     _brlen_max,
                                                                     RAXML_BFGS_FACTOR,
                                                                     _param_epsilon,
                                                                     lh_epsilon);
              break;
          }

          LOG_DEBUG << "\t - after freeR: logLH = " << new_loglh << endl;
          //    LOG_DEBUG << "\t - after freeR/crosscheck: logLH = " << loglh() << endl;

          coraxlib_check_error("ERROR in FreeRate rates/weights optimization");
          assert_lh_improvement(cur_loglh, new_loglh, "FREE RATES");
          cur_loglh = new_loglh;
        }
        break;
      case CORAX_OPT_PARAM_BRANCHES_ITERATIVE:
        /* optimize BRLEN */
        if (params_to_optimize & CORAX_OPT_PARAM_BRANCHES_ITERATIVE)
        {
          new_loglh = optimize_branches(lh_epsilon, 0.25);

          assert_lh_improvement(cur_loglh, new_loglh, "BRLEN");
          cur_loglh = new_loglh;
        }
        break;
      default:
        assert(0);
    }
  }


  return new_loglh;
}



double TreeInfo::spr_round(spr_round_params &params)
{
  double loglh = corax_algo_spr_round(_pll_treeinfo, params.radius_min, params.radius_max,
                               params.ntopol_keep, params.thorough, _brlen_opt_method,
                               _brlen_min, _brlen_max, RAXML_BRLEN_SMOOTHINGS,
                               params.lh_epsilon_brlen_full,
                               params.subtree_cutoff > 0. ? &params.cutoff_info : nullptr,
                               params.subtree_cutoff,
                               params.lh_epsilon_brlen_triplet,
                               _use_spr_fastclv,
                               params.total_moves,
                               params.increasing_moves);

  if (corax_errno == CORAX_OPT_ERROR_NEWTON_WORSE_LK)
  {
    throw runtime_error(string(corax_errmsg) +
                        "\nHINT:  Please try to re-run with \"--blopt nr_safe\"");
  }

  coraxlib_check_error("ERROR in SPR round");

  if (params.total_moves) {
    LOG_DEBUG << "SPR moves = " << (*params.total_moves) <<
      ", Increasing moves = " << (*params.increasing_moves) << endl;
  }

  assert(isfinite(loglh) && loglh);

  return loglh;
}

double TreeInfo::nni_round(nni_round_params &params) {
  double loglh = corax_algo_nni_round(_pll_treeinfo,
                                      params.tolerance,
                                      _brlen_opt_method,
                                      _brlen_min,
                                      _brlen_max,
                                      RAXML_BRLEN_SMOOTHINGS,
                                      params.lh_epsilon,
                                      false);

  coraxlib_check_error("ERROR in NNI round");

  assert(isfinite(loglh) && loglh);

  return loglh;
}

void TreeInfo::set_topology_constraint(const Tree &cons_tree)
{
  if (!cons_tree.empty()) {
    int retval = corax_treeinfo_set_constraint_tree(_pll_treeinfo, &cons_tree.pll_utree(),
                                                    _use_old_constraint ? 1 : 0);

    if (!retval)
      coraxlib_check_error("ERROR: Cannot set topological constraint");
  }
}

void TreeInfo::compute_ancestral(const AncestralStatesSharedPtr &ancestral,
                                 const PartitionAssignment &part_assign)
{
  corax_ancestral_t *pll_ancestral = corax_treeinfo_compute_ancestral(_pll_treeinfo);

  if (!pll_ancestral)
    coraxlib_check_error("Unable to compute ancestral states", true);

  assert(pll_ancestral->partition_count > 0 && pll_ancestral->partition_indices);

  if (ParallelContext::master_thread())
    assign_tree(*ancestral, *pll_ancestral);

  assign_probs(*ancestral, *pll_ancestral, part_assign);

  corax_treeinfo_destroy_ancestral(pll_ancestral);
}

void TreeInfo::sh_support(const sh_support_params &params, doubleVector &support_values)
{
  double *supports = nullptr;

  /* only the master thread will store the support values */
  if (ParallelContext::master_thread()) {
    support_values.resize(_pll_treeinfo->tree->edge_count);
    supports = support_values.data();
  }

  int retval = corax_algo_sh_support(_pll_treeinfo,
                                     params.tolerance,
                                     supports,
                                     params.num_bootstraps,
                                     (const unsigned int **) params.bsrep_site_weights.data(),
                                     params.sh_epsilon,
                                     _brlen_opt_method,
                                     _brlen_min,
                                     _brlen_max,
                                     RAXML_BRLEN_SMOOTHINGS,
                                     params.lh_epsilon);

  if (!retval)
    coraxlib_check_error("ERROR: Cannot compute SH-aLRT support values!");
}


void assign(PartitionedMSA &parted_msa, const TreeInfo &treeinfo)
{
  const corax_treeinfo_t &pll_treeinfo = treeinfo.pll_treeinfo();

  if (parted_msa.part_count() != pll_treeinfo.partition_count)
    throw runtime_error("Incompatible arguments");

  for (size_t p = 0; p < parted_msa.part_count(); ++p) {
    if (!pll_treeinfo.partitions[p])
      continue;

    Model model(parted_msa.model(p));
    assign(model, treeinfo, p);
    parted_msa.model(p, std::move(model));
  }
}

void assign(Model &model, const TreeInfo &treeinfo, size_t partition_id)
{
  const corax_treeinfo_t &pll_treeinfo = treeinfo.pll_treeinfo();

  if (partition_id >= pll_treeinfo.partition_count)
    throw out_of_range("Partition ID out of range");

  if (!pll_treeinfo.partitions[partition_id])
    return;

  assign(model, pll_treeinfo.partitions[partition_id]);
  if (model.ratehet_mode() == CORAX_UTIL_MIXTYPE_GAMMA) 
    model.alpha(pll_treeinfo.alphas[partition_id]);
  if (pll_treeinfo.brlen_scalers)
    model.brlen_scaler(pll_treeinfo.brlen_scalers[partition_id]);
}

void assign_models(TreeInfo &treeinfo, const ModelMap &models)
{
  const corax_treeinfo_t &pll_treeinfo = treeinfo.pll_treeinfo();
  for (auto &m: models) {
    if (!pll_treeinfo.partitions[m.first])
      continue;

    treeinfo.model(m.first, m.second);
  }
}

void build_clv(ProbVector::const_iterator probs, unsigned int states, size_t sites,
               const vector<bool> &site_mask, bool normalize, std::vector<double> &clv)
{
  auto clvp = clv.begin();

  for (size_t i = 0; i < sites; ++i)
  {
    if (site_mask.empty() || site_mask[i])
    {
      double sum = 0.;
      for (auto j = 0U; j < states; ++j)
        sum += probs[j];

      for (auto j = 0U; j < states; ++j)
      {
        if (sum > 0.)
          clvp[j] = normalize ? probs[j] / sum : probs[j];
        else
          clvp[j] = 1.0;
      }

      clvp += states;
    }

    /* NB: clv has to be padded, but msa arrays are not! */
    probs += states;
  }

  assert(clvp == clv.end());
}

void set_partition_tips(const Options &opts, const MSA &msa, const IDVector &tip_msa_idmap,
                        const PartitionRange &part_region,
                        corax_partition_t *partition, const corax_state_t *charmap)
{
  /* get "true" sequence offset considering that MSA can be partially loaded */
  auto seq_offset = msa.get_local_offset(part_region.start);

  //  printf("\n\n rank %lu, GLOBAL OFFSET %lu, LOCAL OFFSET %lu \n\n", ParallelContext::proc_id(), part_region.start, seq_offset);

  /* set pattern weights */
  if (!msa.weights().empty())
    corax_set_pattern_weights(partition, msa.weights().data() + seq_offset);

  if (opts.use_prob_msa && msa.probabilistic())
  {
    assert(!(partition->attributes & CORAX_ATTRIB_PATTERN_TIP));
    assert(partition->states == msa.states());

    auto normalize = !msa.normalized();

    // we need a coraxlib function for that!
    auto clv_size = partition->sites * partition->states;
    std::vector<double> tmp_clv(clv_size);
    for (unsigned int tip_id = 0; tip_id < partition->tips; ++tip_id) {
      auto seq_id = tip_msa_idmap.empty() ? tip_id : tip_msa_idmap[tip_id];
      auto prob_start = msa.probs(seq_id, seq_offset);
      vector<bool> empty_site_mask;
      build_clv(prob_start, partition->states, partition->sites, empty_site_mask, normalize, tmp_clv);
      corax_set_tip_clv(partition, tip_id, tmp_clv.data(), CORAX_FALSE);
    }
  } else {
    for (unsigned int  tip_id = 0; tip_id < partition->tips; ++tip_id) {
      auto seq_id = tip_msa_idmap.empty() ? tip_id : tip_msa_idmap[tip_id];
      corax_set_tip_states(partition, tip_id, charmap, msa.at(seq_id).c_str() + seq_offset);
    }
  }
}

void set_partition_tips(const Options &opts, const MSA &msa, const IDVector &tip_msa_idmap,
                        const PartitionRange &part_region,
                        corax_partition_t *partition, const corax_state_t *charmap,
                        const vector<bool>& site_mask,
                        const uintVector &weights,
                        const doubleVector &fp_weights)
{
  const auto pstart = msa.get_local_offset(part_region.start);
  const auto plen = part_region.length;
  const auto pend = pstart + plen;
  const auto corax_num_sites = partition->sites;
  doubleVector comp_fp_weights;
  uintVector comp_weights;

  if (!weights.empty())
  {
    /* compress weights array by removing all zero entries */
    for (size_t j = pstart; j < pend; ++j)
    {
      if (site_mask.empty() || site_mask[j - pstart])
        comp_weights.push_back(weights[j]);
    }
    assert(comp_weights.size() == corax_num_sites);
  }

  if (!fp_weights.empty())
  {
    /* compress weights array by removing all zero entries */
    for (size_t j = pstart; j < pend; ++j)
    {
      if (site_mask.empty() || site_mask[j - pstart])
       comp_fp_weights.push_back(fp_weights[j]);
    }
    assert(comp_fp_weights.size() == corax_num_sites);
  }

  if (!comp_weights.empty())
     corax_set_pattern_weights(partition, comp_weights.data());
  if (!comp_fp_weights.empty())
    corax_set_fp_weights(partition, comp_fp_weights.data());

  /* now set tip sequences, ignoring all columns with zero weights */
  if (opts.use_prob_msa && msa.probabilistic()) {
    assert(!(partition->attributes & CORAX_ATTRIB_PATTERN_TIP));
    assert(partition->states == msa.states());

    auto normalize = !msa.normalized();

    auto clv_size =  partition->sites * partition->states;
    std::vector<double> tmp_clv(clv_size);
    for (auto tip_id = 0U; tip_id < partition->tips; ++tip_id) {
      auto seq_id = tip_msa_idmap.empty() ? tip_id : tip_msa_idmap[tip_id];
      auto prob_start = msa.probs(seq_id, pstart);
      build_clv(prob_start, partition->states, plen, site_mask, normalize, tmp_clv);
      corax_set_tip_clv(partition, tip_id, tmp_clv.data(), CORAX_FALSE);
    }
  } else {
    std::vector<char> bs_seq(plen);
    for (auto tip_id = 0U; tip_id < partition->tips; ++tip_id) {
      auto seq_id = tip_msa_idmap.empty() ? tip_id : tip_msa_idmap[tip_id];
      const char *full_seq = msa.at(seq_id).c_str();
      size_t pos = 0;
      for (size_t j = pstart; j < pend; ++j)
      {
        if (site_mask.empty() || site_mask[j - pstart])
          bs_seq[pos++] = full_seq[j];
      }
      assert(pos == corax_num_sites);

      corax_set_tip_states(partition, tip_id, charmap, bs_seq.data());
    }
  }


}

corax_partition_t *create_pll_partition(const Options &opts, const MSA &msa, const Model &model,
                                        const IDVector &tip_msa_idmap,
                                        const PartitionRange &part_region, const uintVector &weights, const doubleVector &fp_weights)
{
  const auto pstart = msa.get_local_offset(part_region.start);

  //  printf("\n\n rank %lu, GLOBAL OFFSET %lu, LOCAL OFFSET %lu \n\n", ParallelContext::proc_id(), part_region.start, pstart);

  /* skip sites with zero weights -> only with INTEGER weights!
   * NB; site_mask array is indexed by thread-local site index (pstart -> 0)!  */
  vector<bool> site_mask;
  if (!weights.empty() && fp_weights.empty())
  {
    assert(pstart + part_region.length <= weights.size());
    site_mask.resize(part_region.length);
    for (size_t i = 0; i < site_mask.size(); ++i)
      site_mask[i] = (weights[pstart + i] > 0);
  }

  /* part_length doesn't include columns with zero weight */
  const size_t part_length = site_mask.empty()
                               ? part_region.length
                               : std::count(site_mask.cbegin(), site_mask.cend(), true);

//  LOG_INFO << "partlen: "  << part_region.length << " / " << part_length << endl;

  unsigned int attrs = 0;

  if (opts.simd_arch > CORAX_ATTRIB_ARCH_SSE &&
      model.num_states() * model.num_ratecats() < 4) {
    /* AVX needs at least 4 CLV elements per site -> fall back to SSE */
    attrs = CORAX_ATTRIB_ARCH_SSE;
  } else
    attrs = opts.simd_arch;


  if (opts.use_rate_scalers && model.num_ratecats() > 1) {
    attrs |= CORAX_ATTRIB_RATE_SCALERS;
  }

  if (opts.use_repeats) {
    assert(!(opts.use_prob_msa));
    attrs |= CORAX_ATTRIB_SITE_REPEATS;
  } else if (opts.use_tip_inner) {
    assert(!(opts.use_prob_msa));
    // 1) SSE3 tip-inner kernels are not implemented so far, so generic version will be faster
    // 2) same for state-rich models
    if (opts.simd_arch != CORAX_ATTRIB_ARCH_SSE && model.num_states() <= 20) {
      // TODO: use proper auto-tuning
      const unsigned long min_len_ti = model.num_states() > 4 ? 40 : 100;
      if ((unsigned long) part_length > min_len_ti)
        attrs |= CORAX_ATTRIB_PATTERN_TIP;
    }
  }

  // NOTE: if partition is split among multiple threads, asc. bias correction must be applied only once!
  if (model.ascbias_type() == AscBiasCorrection::lewis ||
      (model.ascbias_type() != AscBiasCorrection::none && part_region.master())) {
    attrs |= CORAX_ATTRIB_AB_FLAG;
    attrs |= (unsigned int) model.ascbias_type();
  }

  BasicTree tree(msa.size());
  corax_partition_t *partition = corax_partition_create(
    (unsigned int) tree.num_tips(),     /* number of tip sequences */
    (unsigned int) tree.num_inner(),    /* number of CLV buffers */
    model.num_states(),                 /* number of states in the data */
    (unsigned int) part_length,         /* number of alignment sites/patterns */
    model.num_submodels(),              /* number of different substitution models (LG4 = 4) */
    (unsigned int) tree.num_branches(), /* number of probability matrices */
    model.num_ratecats(),               /* number of (GAMMA) rate categories */
    (unsigned int) tree.num_inner(),    /* number of scaling buffers */
    attrs                               /* list of flags (SSE3/AVX, TIP-INNER special cases etc.) */
  );

  coraxlib_check_error("ERROR creating pll_partition");
  assert(partition);

  if (part_region.master() && !model.ascbias_weights().empty())
    corax_set_asc_state_weights(partition, model.ascbias_weights().data());

  set_partition_tips(opts, msa, tip_msa_idmap, part_region, partition, model.charmap(),
                     site_mask, weights, fp_weights);

  assign(partition, model);

  return partition;
}

void TreeInfo::custom_reduce(void *parallel_context, void (*parallel_reduce_cb)(void *, double *, size_t, int))
{
  corax_treeinfo_set_parallel_context(_pll_treeinfo, parallel_context, parallel_reduce_cb);
}
