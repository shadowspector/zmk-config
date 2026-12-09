# Custom features for this config. They run on the central (left) half only.
if ((NOT CONFIG_ZMK_SPLIT) OR CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
  target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_SELECT_WORD app PRIVATE src/behaviors/behavior_select_word.c)
  target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_AFTER_KEY_MORPH app PRIVATE src/behaviors/behavior_after_key_morph.c)
  target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_ORBITAL_MOUSE app PRIVATE src/behaviors/behavior_orbital_mouse.c)
  target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_BT_FLIP app PRIVATE src/behaviors/behavior_bt_flip.c)
  # Super Leader must come before Sentence Case so it sees keys first.
  target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_SUPER_LEADER app PRIVATE src/behaviors/behavior_super_leader.c)
  target_sources_ifdef(CONFIG_ZMK_SENTENCE_CASE app PRIVATE src/sentence_case.c)
  if (CONFIG_ZMK_SENTENCE_CASE)
    target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_SENTENCE_CASE app PRIVATE src/behaviors/behavior_sentence_case.c)
  endif()
endif()
