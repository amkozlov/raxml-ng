#include <stdexcept>
#include <algorithm>

#include "MSA.hpp"

using namespace std;

MSA::MSA(const RangeList& rl) : _length(0), _states(0), _pll_msa(NULL), _dirty(false)
{
  local_seq_ranges(rl);
}

MSA::MSA(const corax_msa_t *pll_msa) :
    _length(0), _num_sites((size_t) pll_msa->length), _states(0), _pll_msa(nullptr)
{
  for (auto i = 0; i < pll_msa->count; ++i)
  {
    append(string(pll_msa->sequence[i], (size_t) pll_msa->length),
           pll_msa->label ? pll_msa->label[i] : "");
  }

  update_pll_msa();
}

MSA::MSA(MSA&& other) : _length(other._length), _num_sites(other._num_sites),
    _sequences(std::move(other._sequences)), _labels(std::move(other._labels)),
    _label_id_map(std::move(other._label_id_map)), _site_names(std::move(other._site_names)),
    _weights(std::move(other._weights)), _probs(std::move(other._probs)),
    _local_seq_ranges(std::move(other._local_seq_ranges)), _states(other._states),
    _pll_msa(other._pll_msa), _dirty(other._dirty)
{
  other._length = other._num_sites = 0;
  other._pll_msa = nullptr;
  other._dirty = false;
};

MSA::~MSA()
{
  free_pll_msa();
}

MSA& MSA::operator=(MSA&& other)
{
  if (this != &other)
  {
    // release the current object’s resources
    free_pll_msa();
    _weights.clear();
    _sequences.clear();
    _labels.clear();
    _label_id_map.clear();
    _site_names.clear();

    // steal other’s resource
    _length = other._length;
    _num_sites = other._num_sites;
    _pll_msa = other._pll_msa;
    _weights = std::move(other._weights);
    _sequences = std::move(other._sequences);
    _labels = std::move(other._labels);
    _label_id_map = std::move(other._label_id_map);
    _probs = std::move(other._probs);
    _local_seq_ranges = std::move(other._local_seq_ranges);
    _states = other._states;
    _site_names = std::move(other._site_names);
    _dirty = other._dirty;

    // reset other
    other._length = other._num_sites = other._states = 0;
    other._pll_msa = nullptr;
    other._dirty = false;
  }
  return *this;
}

void MSA::free_pll_msa() noexcept
{
  if (_pll_msa)
  {
    free(_pll_msa->sequence);
    if (_pll_msa->label)
      free(_pll_msa->label);
    free(_pll_msa);
    _pll_msa = nullptr;
  }
}

void MSA::append(const string& sequence, const string& header)
{
  if(_length && sequence.length() != (size_t) _length)
    throw runtime_error{string("Tried to insert sequence to MSA of unequal length: ") + sequence};

  _sequences.push_back(sequence);

  if (!header.empty())
  {
    _labels.push_back(header);
    _label_id_map[header] = _labels.size() - 1;
  }

  if (!_length)
  {
    _length = sequence.length();
    if (!_num_sites)
      _num_sites = _length;
  }

  _dirty = true;
}

void MSA::compress_patterns(const corax_state_t * charmap, bool store_backmap)
{
  update_pll_msa();

  assert(_pll_msa->count && _pll_msa->length);

  size_t uncompressed_length = (size_t) _pll_msa->length;
  unsigned int * backmap_ptr = nullptr;

  if (store_backmap || !_weights.empty())
  {
    _site_pattern_map.resize(uncompressed_length);
    backmap_ptr = _site_pattern_map.data();
  }

  unsigned int * w = corax_compress_site_patterns_msa(_pll_msa,
                                                    charmap,
                                                    backmap_ptr);

  if (!w)
    coraxlib_check_error("Pattern compression failed: ", true);

  assert(_pll_msa->length > 0);

  /* set new, compressed length which has been updated in pll_msa */
  _length = (size_t) _pll_msa->length;

  //if (_weights.empty())
  _weights = WeightVector(w, w + _pll_msa->length);
  /* else
  {
    /* external weights specified -> use site_pattern_map to generate a compressed weight vector
    assert(_weights.size() == uncompressed_length);
    assert(!_site_pattern_map.empty());
    WeightVector new_weights(_length, 0);
    for (size_t i = 0; i < _site_pattern_map.size(); ++i)
      new_weights[_site_pattern_map[i]] += _weights[i];
    _weights = std::move(new_weights);
  }*/

  for (auto& entry : _sequences)
    entry.resize(_length);

  _dirty = false;
  free(w);
}

void MSA::set_id_weights()
{
    _weights = WeightVector(_length, 1);
}


const corax_msa_t * MSA::pll_msa() const
{
  update_pll_msa();
  return _pll_msa;
}

corax_msa_t * MSA::pll_msa_nonconst() const
{
  update_pll_msa();
  return _pll_msa;
}

void MSA::update_pll_msa() const
{
  if (!_pll_msa)
  {
    _pll_msa = (corax_msa_t *) calloc(1, sizeof(corax_msa_t));
    _dirty = true;
  }

  assert(_labels.empty() || _labels.size() == _sequences.size());

  if (_dirty)
  {
    _pll_msa->count = (int) size();
    _pll_msa->length = (int) length();

    size_t i = 0;
    _pll_msa->sequence = (char **) calloc((size_t) _pll_msa->count, sizeof(char *));
    for (const auto& entry : _sequences)
    {
      _pll_msa->sequence[i] = (char *) entry.c_str();
      ++i;
    }
    assert(i == size());

    if (!_labels.empty())
    {
      i = 0;
      _pll_msa->label = (char **) calloc((size_t) _pll_msa->count, sizeof(char *));
      for (const auto& entry : _labels)
      {
        _pll_msa->label[i] = (char *) entry.c_str();
        ++i;
      }
      assert(i == size());
    }

    _dirty = false;
  }
}

void MSA::states(size_t states)
{
  _states = states;
  if (size() > 0)
  {
    _probs.resize(size());
    for (auto& v: _probs)
    {
      v.resize(_length * _states);
    }
  }
}

ProbVector::const_iterator MSA::probs(size_t index, size_t site) const
{
  return _probs.at(index).cbegin() + (doubleVector::difference_type) (site * _states);
}

ProbVector::iterator MSA::probs(size_t index, size_t site)
{
  return _probs.at(index).begin() + (doubleVector::difference_type) (site * _states);
}

bool MSA::normalized() const
{
  if (!probabilistic())
    return true;

  for (const auto& pv: _probs)
  {
    for (auto p: pv)
    {
      if (p > 1.)
        return false;
    }
  }

  return true;
}

doubleVector MSA::state_freqs() const
{
  assert(_states > 0);

  double sum = 0;
  doubleVector freqs(_states, 0.);
  for (const auto& pv: _probs)
  {
    for (auto p = pv.cbegin(); p != pv.cend();)
    {
      for (size_t i = 0; i < _states; ++i, ++p)
      {
        freqs[i] += *p;
        sum += *p;
      }
    }
  }

  assert(sum > 0.);

//  double total_bases = _length * size();
  for (size_t i = 0; i < _states; ++i)
    freqs[i] /= sum;

  return freqs;
}

void MSA::remove_sites(const std::vector<size_t>& site_indices)
{
  if (site_indices.empty())
    return;

  assert(_length);

  auto sorted_indicies = site_indices;

  std::sort(sorted_indicies.begin(), sorted_indicies.end());

  if (sorted_indicies.back() >= _length)
    throw out_of_range("Invalid site index");

  auto new_length = _length - sorted_indicies.size();
  for (auto& s: _sequences)
  {
    size_t pos = 0;
    auto ignore = sorted_indicies.cbegin();
    for (size_t i = 0; i < s.size(); ++i)
    {
      if (ignore == sorted_indicies.cend() || i != *ignore)
      {
        s[pos++] = s[i];
      }
      else
        ignore++;
    }
    assert(pos == new_length);
    s.resize(new_length);
  }

  if (!_weights.empty())
  {
    assert(_weights.size() == _length);
    _num_sites = 0;
    size_t pos = 0;
    auto ignore = sorted_indicies.cbegin();
    for (size_t i = 0; i < _weights.size(); ++i)
    {
      if (ignore == sorted_indicies.cend() || i != *ignore)
      {
        _weights[pos++] = _weights[i];
        _num_sites += _weights[i];
      }
      else
        ignore++;
    }
    assert(pos == new_length);
    _weights.resize(new_length);
  }
  else
    _num_sites = new_length;

  _length = new_length;
  _dirty = true;
}

void MSA::remove_taxa(const IDSet& taxon_ids)
{
  if (taxon_ids.empty())
    return;

  MSA::container new_sequences;
  MSA::container new_labels;
  _label_id_map.clear();
  auto ignore = taxon_ids.cbegin();
  for (size_t i = 0; i < _sequences.size(); ++i)
  {
    if (ignore == taxon_ids.cend() || i != *ignore)
    {
      new_sequences.push_back(_sequences[i]);
      if (!_labels.empty())
      {
        const auto label = _labels[i];
        new_labels.push_back(label);
        _label_id_map[label] = new_labels.size() - 1;
      }
    }
    else
      ignore++;
  }

  _sequences = std::move(new_sequences);
  _labels = std::move(new_labels);

  _dirty = true;
}

void MSA::update_num_sites()
{
  if (!_weights.empty())
    _num_sites =  std::accumulate(_weights.begin(), _weights.end(), 0ul);
}

void MSA::weights(const WeightVector& v)
{
  _weights = v;
  update_num_sites();
}

void MSA::weights(WeightVector&& v)
{
  _weights = std::move(v);
  update_num_sites();
}

void MSA::site_pattern_map(const WeightVector& v)
{
  _site_pattern_map = v;
}

void MSA::site_pattern_map(WeightVector&& v)
{
  _site_pattern_map = std::move(v);
}

const RangeList& MSA::local_seq_ranges() const
{
  return _local_seq_ranges;
}

void MSA::local_seq_ranges(const RangeList& rl)
{
  _local_seq_ranges.assign(rl.cbegin(), rl.cend());
  std::sort(_local_seq_ranges.begin(), _local_seq_ranges.end(),
            [](const Range& a, const Range& b) { return a.start < b.start; });

  _num_sites = 0;
  for (const auto& r: _local_seq_ranges)
    _num_sites += r.length;
}

size_t MSA::get_local_offset(size_t global_offset) const
{
  if (_local_seq_ranges.empty())
    return global_offset;
  else
  {
    size_t range_offset = 0;
    for (const auto& r: _local_seq_ranges)
    {
      assert(range_offset <= r.start);
      if (r.start <= global_offset && r.start+r.length > global_offset)
      {
        return range_offset + (global_offset - r.start);
      }
      else
        range_offset += r.length;
    }
    throw runtime_error("MSA: offset " + to_string(global_offset) + " is outside of local range!");
  }
}

void MSA::site_name(size_t index, const std::string& name)
{
  if (index >= _length)
    throw out_of_range("Invalid site index: " + to_string(_length));

  if (_site_names.size() < _length)
    _site_names.resize(_length);

  _site_names[index] = name;
}
