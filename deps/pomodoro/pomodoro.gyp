{
  # Header-only. Dependents may additionally define POMODORO_USE_SIMDUTF
  # and/or POMODORO_USE_FAST_FLOAT and add the corresponding include
  # directories.
  'targets': [
    {
      'target_name': 'pomodoro',
      'type': 'none',
      'direct_dependent_settings': {
        'include_dirs': ['include'],
      },
    },
  ]
}
