{
  # Header-only. Dependents may additionally define IGNAME_USE_SIMDUTF and/or
  # IGNAME_USE_FAST_FLOAT and add the corresponding include directories.
  'targets': [
    {
      'target_name': 'igname',
      'type': 'none',
      'direct_dependent_settings': {
        'include_dirs': ['include'],
      },
    },
  ]
}
