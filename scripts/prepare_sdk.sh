# prepare_sdk.sh
# author: seung hee, lee
# purpose: prepare sdk environment (idf.py)
# usage: source scripts/prepare_sdk.sh

if [ -n "${BASH_SOURCE[0]}" ]; then
    _script_path="${BASH_SOURCE[0]}"
else
    _script_path="$0"  # zsh
fi
_project_path="$(cd "$(dirname "${_script_path}")/.." && pwd)"

# ignore any other esp-idf environment activated in the current shell
unset IDF_PATH IDF_PYTHON_ENV_PATH
export IDF_CCACHE_ENABLE=1
source "${_project_path}/esp-idf/export.sh"

unset _script_path _project_path
