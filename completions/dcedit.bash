# bash completion for dcedit
_dcedit() {
    local cur=${COMP_WORDS[COMP_CWORD]} prev=${COMP_WORDS[COMP_CWORD - 1]} words=
    COMPREPLY=()
    case $prev in
    -t | --theme) words='default midnight nord gruvbox dracula solarized ember paper green snow amber contrast colorblind mono terminal aurora forest candy lagoon neon fjord harvest tokyo-night catppuccin rose-pine slate teletext blue' ;;
    --color) words='auto true 256 16 none' ;;
    *)
        # file names are left to "complete -o default"
        [[ $cur == -* ]] || return
        words='--follow --last --theme --color --ascii --unicode --no-mouse --help --version'
        ;;
    esac
    # shellcheck disable=SC2207
    COMPREPLY=($(compgen -W "$words" -- "$cur"))
}
complete -o default -F _dcedit dcedit
